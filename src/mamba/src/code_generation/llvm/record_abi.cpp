#include <code_generation/llvm/emitter.h>
#include <code_generation/source_error.h>
#include <messages.h>

#include <algorithm>
#include <set>

#include <llvm/IR/Attributes.h>
#include <llvm/TargetParser/Triple.h>

namespace mamba::codegen {
    namespace {
        // Jvav keeps its ordinary record values until all translation units are
        // linked. Only the actual C boundary needs register/stack coercion.
        enum class passing { scalar, direct, indirect, stack };
        struct transport {
            passing how;
            llvm::Type* source;
            llvm::SmallVector<llvm::Type*, 2> parts;
            llvm::Align alignment{1};
            std::size_t bytes = 0;
        };

        struct classification {
            bool unaligned = false;
            bool homogeneous = true;
            type_symbol element = type_symbol::error;
            bool integer[2]{};
            std::size_t used[2]{};
            unsigned members = 0;
        };

        struct c_signature {
            llvm::Module& module;
            const compilation_context& compilation;
            symbol_id id;
            llvm::LLVMContext& ir = module.getContext();
            llvm::Triple target{module.getTargetTriple()};
            unsigned general = 0, floating = 0;

            [[noreturn]] void unsupported() const {
                const auto& symbol = compilation[id];
                throw source_error(id.file_index, symbol.name_span,
                    compilation.files[id.file_index].syntax.language(msg::ffi_record, symbol.name));
            }

            void inspect(classification& out, type_symbol type, std::size_t offset) const {
                const auto& decl = compilation.declarations;
                type = decl.representation(type);
                const auto layout = decl.layout_of(type);
                if (offset % layout.alignment) out.unaligned = true;
                if (is_struct_type(type)) {
                    const auto& record = decl.native_definition(type);
                    if (record.fields.empty() || record.span_pointer != type_symbol::error) unsupported();
                    const auto before = out.members;
                    unsigned largest = 0;
                    for (std::size_t i = 0; i < record.fields.size(); ++i) {
                        if (record.is_union) out.members = before;
                        inspect(out, record.fields[i].second, offset + layout.offsets[i]);
                        largest = std::max(largest, out.members);
                    }
                    if (record.is_union) out.members = largest;
                } else if (is_fixed_array(type)) {
                    const auto element = fixed_element(type);
                    const auto stride = decl.layout_of(element).size;
                    for (std::size_t i = 0; i < fixed_length(type); ++i) inspect(out, element, offset + i * stride);
                } else {
                    if (offset < 16) {
                        const auto slot = offset / 8;
                        out.used[slot] = std::max(out.used[slot], offset % 8 + layout.size);
                        out.integer[slot] |= !is_floating(type);
                    }
                    if (out.element == type_symbol::error) out.element = type;
                    if (is_floating(type) && type == out.element) ++out.members;
                    else out.homogeneous = false;
                }
            }

            transport classify(type_symbol type, llvm::Type* value, bool result, bool reference) {
                // A reference always occupies one address register, even if
                // its referent would require an indirect result or several parts.
                if (reference || !is_struct_type(type)) {
                    if (!result) ++(value->isFloatingPointTy() ? floating : general);
                    return { passing::scalar, value, { value } };
                }
                const auto layout = compilation.declarations.layout_of(type);
                const auto size = layout.size;
                if (!size || layout.alignment > 16) unsupported();
                transport part{ passing::direct, value, {}, llvm::Align(layout.alignment), size };
                auto integer = [&](unsigned bytes) { return llvm::IntegerType::get(ir, bytes * 8); };
                auto indirect = [&](bool stack) {
                    part.how = stack ? passing::stack : passing::indirect;
                    part.parts = { llvm::PointerType::getUnqual(ir) };
                    if (stack) part.alignment = std::max(part.alignment, llvm::Align(8));
                    else if (!result && target.isX86()) part.alignment = llvm::Align(16);
                    if (result && target.isX86()) ++general;
                };
                if (compilation.declarations.span_pointer(type) != type_symbol::error) unsupported();
                if (target.getArch() == llvm::Triple::x86_64 && (target.isOSWindows() || target.isUEFI())) {
                    if (size == 1 || size == 2 || size == 4 || size == 8) part.parts.push_back(integer(size));
                    else indirect(false);
                } else if (target.getArch() == llvm::Triple::x86_64) {
                    classification fields;
                    if (size <= 16) inspect(fields, type, 0);
                    if (size > 16 || fields.unaligned) {
                        indirect(!result);
                    } else {
                        unsigned gp = 0, fp = 0;
                        for (unsigned at = 0; at < size; at += 8) {
                            // Trailing alignment padding does not consume a register.
                            if (!fields.used[at / 8]) break;
                            if (fields.integer[at / 8]) {
                                const auto bytes = fields.used[at / 8];
                                part.parts.push_back(integer(bytes));
                                ++gp;
                            } else {
                                part.parts.push_back(fields.used[at / 8] == 4 ? llvm::Type::getFloatTy(ir) : llvm::Type::getDoubleTy(ir));
                                ++fp;
                            }
                        }
                        // SysV rolls back the entire aggregate if either
                        // register bank cannot accommodate all its eightbytes.
                        if (!result && (general + gp > 6 || floating + fp > 8)) indirect(true);
                        else if (!result) {
                            general += gp;
                            floating += fp;
                        }
                    }
                } else if (target.getArch() == llvm::Triple::aarch64) {
                    classification fields;
                    if (size <= 32) inspect(fields, type, 0);
                    const bool win_vararg = target.isOSWindows() && !result &&
                        std::get<function_symbol>(compilation[id].value).c_variadic;
                    if (!win_vararg && fields.homogeneous && fields.members && fields.members <= 4 &&
                        size == fields.members * stride(fields.element)) {
                        part.parts.push_back(llvm::ArrayType::get(llvm_type(ir, fields.element, compilation), fields.members));
                    } else if (size > 16) indirect(false);
                    else if (size <= 8) part.parts.push_back(integer(result ? size : 8));
                    else if (layout.alignment == 16) part.parts.push_back(integer(16));
                    else part.parts.push_back(llvm::ArrayType::get(integer(8), 2));
                } else unsupported();
                if (part.parts.empty()) unsupported();
                return part;
            }

            void lower(llvm::Function& logical) {
                const auto& fn = std::get<function_symbol>(compilation[id].value);
                const auto result = classify(fn.return_type, logical.getReturnType(), true, compilation.function_syntax(id).result_reference != borrow_kind::none);
                const bool sret = result.how == passing::indirect;
                llvm::SmallVector<llvm::Type*> types;
                llvm::SmallVector<transport> arguments;
                if (sret) types.push_back(result.parts.front());
                for (auto param : fn.parameters) {
                    const auto& parameter = std::get<parameter_symbol>(compilation[param].value);
                    if (parameter.borrow != borrow_kind::none && !parameter.reference) unsupported();
                    auto& input = arguments.emplace_back(classify(parameter.type, logical.getArg(arguments.size())->getType(), false, parameter.reference));
                    types.append(input.parts);
                }
                llvm::Type* output = result.parts.front();
                if (sret) output = llvm::Type::getVoidTy(ir);
                else if (result.parts.size() > 1) output = llvm::StructType::get(ir, result.parts);
                auto* type = llvm::FunctionType::get(output, types, logical.isVarArg());
                auto* physical = llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, "", module);
                physical->takeName(&logical);
                physical->setCallingConv(logical.getCallingConv());
                physical->setDLLStorageClass(logical.getDLLStorageClass());
                if (sret) {
                    physical->addParamAttr(0, llvm::Attribute::getWithStructRetType(ir, result.source));
                    physical->addParamAttr(0, llvm::Attribute::getWithAlignment(ir, result.alignment));
                }
                const auto attrs = logical.getAttributes();
                for (auto attr : attrs.getFnAttrs()) physical->addFnAttr(attr);
                for (auto attr : attrs.getRetAttrs()) physical->addRetAttr(attr);
                unsigned n = sret, i = 0;
                for (const auto& input : arguments) {
                    for (auto attr : attrs.getParamAttrs(i++)) physical->addParamAttr(n, attr);
                    if (input.how == passing::stack) {
                        physical->addParamAttr(n, llvm::Attribute::getWithByValType(ir, input.source));
                        physical->addParamAttr(n, llvm::Attribute::getWithAlignment(ir, input.alignment));
                    }
                    n += input.parts.size();
                }

                while (!logical.use_empty()) {
                    auto* call = llvm::dyn_cast<llvm::CallInst>(logical.user_back());
                    if (!call || call->getCalledFunction() != &logical) unsupported();
                    llvm::IRBuilder<> at(call);
                    llvm::IRBuilder<> entry(&call->getFunction()->getEntryBlock(), call->getFunction()->getEntryBlock().begin());
                    auto slot = [&](const transport& item) {
                        // AArch64 may read a whole register for a partial chunk.
                        auto* storage = entry.CreateAlloca(entry.getInt8Ty(), entry.getInt64((item.bytes + 7) & ~std::size_t{7}));
                        storage->setAlignment(item.alignment);
                        return storage;
                    };
                    llvm::SmallVector<llvm::Value*> actual;
                    auto* storage = result.how == passing::scalar ? nullptr : slot(result);
                    if (sret) actual.push_back(storage);
                    unsigned arg = 0;
                    for (const auto& input : arguments) {
                        auto* value = call->getArgOperand(arg++);
                        if (input.how == passing::scalar) {
                            actual.push_back(value);
                            continue;
                        }
                        auto* copy = slot(input);
                        at.CreateAlignedStore(value, copy, input.alignment);
                        if (input.how != passing::direct) actual.push_back(copy);
                        else for (unsigned j = 0; j < input.parts.size(); ++j) {
                            auto* p = at.CreateConstGEP1_64(at.getInt8Ty(), copy, j * 8);
                            actual.push_back(at.CreateAlignedLoad(input.parts[j], p, llvm::Align(1)));
                        }
                    }
                    while (arg < call->arg_size()) actual.push_back(call->getArgOperand(arg++));
                    auto* invocation = at.CreateCall(physical, actual);
                    invocation->setAttributes(physical->getAttributes());
                    invocation->setCallingConv(physical->getCallingConv());
                    if (!call->use_empty()) {
                        llvm::Value* value = invocation;
                        if (storage) {
                            if (!sret) at.CreateAlignedStore(invocation, storage, llvm::Align(1));
                            value = at.CreateAlignedLoad(result.source, storage, result.alignment);
                        }
                        call->replaceAllUsesWith(value);
                    }
                    call->eraseFromParent();
                }
                logical.eraseFromParent();
            }
        };
    }

    void lower_record_abi(llvm::Module& module, const compilation_context& context) {
        std::set<std::string_view> lowered;
        for (const auto& [name, id] : context.functions) {
            const auto& declaration = context.function_syntax(id);
            const auto* external = declaration.external();
            if (!external || external->dynamic()) continue;
            const auto& signature = std::get<function_symbol>(context[id].value);
            const bool record_result = declaration.result_reference == borrow_kind::none && is_struct_type(signature.return_type);
            if (!record_result && !std::ranges::any_of(signature.parameters, [&](auto param) {
                const auto& parameter = std::get<parameter_symbol>(context[param].value);
                return !parameter.reference && is_struct_type(parameter.type);
            })) continue;
            const auto symbol = context.external_name(id);
            auto* fn = module.getFunction(symbol);
            if (!fn || !fn->isDeclaration() || !lowered.insert(symbol).second) continue;
            c_signature{module, context, id}.lower(*fn);
        }
    }
} // namespace mamba::codegen
