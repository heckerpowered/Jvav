#include <code_generation/llvm/emitter.h>

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/xxhash.h>

#include <bit>
#include <stdexcept>

namespace mamba::codegen {
    namespace {
        // File indices and specialization order belong to one compilation.
        // The key shared by different modules uses qualified declarations
        // and length-delimited components, including embedded zero bytes.
        class type_key {
            const compilation_context& context;
            std::string bytes;

            void number(std::uint64_t n) {
                bytes += std::to_string(n);
                bytes += ':';
            }

            void text(std::string_view value) {
                number(value.size());
                bytes.append(value);
            }

            void declaration(std::size_t file, std::string_view name) {
                text(context.module(file));
                text(name);
            }

            void constant(const constant_value& value) {
                if (std::holds_alternative<std::monostate>(value)) bytes += 't';
                else if (const auto* i = std::get_if<std::int32_t>(&value)) {
                    bytes += 'i';
                    number(static_cast<std::uint32_t>(*i));
                } else if (const auto* i = std::get_if<sized_integer>(&value)) {
                    bytes += 'n';
                    type(i->type);
                    text(i->decimal);
                } else if (const auto* flag = std::get_if<bool>(&value)) bytes += *flag ? '1' : '0';
                else if (const auto* f = std::get_if<float>(&value)) {
                    bytes += 'f';
                    number(std::bit_cast<std::uint32_t>(*f));
                } else if (const auto* d = std::get_if<double>(&value)) {
                    bytes += 'd';
                    number(std::bit_cast<std::uint64_t>(*d));
                } else if (const auto* str = std::get_if<constant_string>(&value)) {
                    bytes += 's';
                    text(**str);
                } else if (const auto* items = std::get_if<constant_array>(&value)) {
                    bytes += 'a';
                    number((*items)->elements.size());
                    for (const auto& item : (*items)->elements) constant(item);
                } else if (const auto* address = std::get_if<static_address>(&value)) {
                    if (!address->file) bytes += 'z';
                    else {
                        bytes += 'p';
                        const symbol_id id{ *address->file, address->symbol };
                        declaration(id.file_index, std::holds_alternative<function_symbol>(context[id].value) ? context.linkage_name(id) : context[id].name);
                    }
                } else throw std::logic_error("invalid runtime template value");
            }

            void named_type(const auto& record) {
                const auto& types = context.declarations;
                std::string_view name = record.name;
                if (!record.type_arguments.empty()) name = name.substr(0, name.find('<'));
                declaration(record.file_index, name);
                number(record.type_arguments.size());
                for (const auto& arg : record.type_arguments) {
                    bytes += arg.read_only ? 'r' : 'w';
                    type(arg.type);
                    if (arg.scalar) {
                        bytes += '+';
                        const auto& scalar = types.scalars[*arg.scalar];
                        declaration(scalar.file_index, scalar.name);
                    } else bytes += '-';
                    constant(arg.value);
                }
            }

            void type(type_symbol id) {
                const auto& types = context.declarations;
                if (is_native_type(id)) {
                    const auto& record = types.native_definition(id);
                    bytes += is_class_type(id) ? 'C' : record.is_interface ? 'I' : 'S';
                    named_type(record);
                } else if (is_distinct_type(id)) {
                    bytes += 'D';
                    const auto& scalar = types.distinct_definition(id);
                    named_type(scalar);
                    type(scalar.base);
                } else if (is_enum_type(id)) {
                    bytes += 'E';
                    const auto& e = types.definition(id);
                    declaration(e.file_index, e.name);
                } else if (is_pointer(id)) {
                    bytes += 'P';
                    number(qualifiers(id));
                    type(pointee(id));
                } else if (is_fixed_array(id)) {
                    bytes += 'B';
                    number(fixed_length(id));
                    type(fixed_element(id));
                } else if (has_array_storage(id)) {
                    bytes += is_optional(id) ? '?' : 'A';
                    type(element_type(id));
                } else if (is_function_pointer(id)) {
                    bytes += 'F';
                    const auto& signature = types.signature(id);
                    number(static_cast<unsigned>(signature.abi));
                    number(signature.parameters.size());
                    for (auto parameter : signature.parameters) type(parameter);
                    type(signature.result);
                } else {
                    bytes += 'T';
                    text(types.spelling(id));
                }
            }

        public:
            explicit type_key(const compilation_context& context) : context(context) {}

            std::string encode(type_symbol id) {
                type(id);
                return std::move(bytes);
            }
        };

        // A generated dispatcher only understands its own compilation's
        // capture layout and selector numbering, even with identical names.
        bool local_environment(const compilation_context& context, type_symbol type) {
            const auto base = optional_base(type);
            return is_struct_type(base) && context.declarations.native_definition(base).closure_environment;
        }

        // Most references share one coalesced symbol. When a loader keeps
        // independent addresses, the fingerprint can only reject a mismatch.
        // A positive result still requires equality of every byte.
        llvm::Function* compare_identities(llvm::Module& module) {
            constexpr auto name = ".jvav.same.type";
            if (auto* fn = module.getFunction(name)) return fn;
            auto& context = module.getContext();
            llvm::IRBuilder<> ir(context);
            auto* ptr = ir.getPtrTy();
            auto* signature = llvm::FunctionType::get(ir.getInt1Ty(), { ptr, ptr }, false);
            auto* fn = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage, name, module);
            fn->addFnAttr(llvm::Attribute::AlwaysInline);
            auto* fast = llvm::BasicBlock::Create(context, "identity", fn);
            auto* slow = llvm::BasicBlock::Create(context, "header", fn);
            auto* compare = llvm::BasicBlock::Create(context, "bytes", fn);
            auto* same = llvm::BasicBlock::Create(context, "same", fn);
            auto* different = llvm::BasicBlock::Create(context, "different", fn);
            ir.SetInsertPoint(fast);
            auto* a = fn->getArg(0);
            auto* b = fn->getArg(1);
            ir.CreateCondBr(ir.CreateICmpEQ(a, b), same, slow);
            ir.SetInsertPoint(same);
            ir.CreateRet(ir.getTrue());
            ir.SetInsertPoint(different);
            ir.CreateRet(ir.getFalse());
            ir.SetInsertPoint(slow);
            auto word = [&](llvm::Value* base, unsigned i) { return ir.CreateConstGEP1_64(ir.getInt64Ty(), base, i); };
            auto load = [&](llvm::Value* base, unsigned i) { return ir.CreateLoad(ir.getInt64Ty(), word(base, i)); };
            auto* size = load(a, 1);
            auto* equal = ir.CreateICmpEQ(load(a, 0), load(b, 0));
            ir.CreateCondBr(ir.CreateAnd(equal, ir.CreateICmpEQ(size, load(b, 1))), compare, different);
            ir.SetInsertPoint(compare);
            auto* length = ir.getIntNTy(integer_width(usize_type));
            auto memcmp = module.getOrInsertFunction("memcmp", ir.getInt32Ty(), ptr, ptr, length);
            auto* result = ir.CreateCall(memcmp, { word(a, 2), word(b, 2), ir.CreateZExtOrTrunc(size, length) });
            ir.CreateRet(ir.CreateICmpEQ(result, ir.getInt32(0)));
            return fn;
        }
    }

    // A value carries the contracts of its actual type. Lookup depends only
    // on the number of its bases, even in a separately compiled consumer.
    llvm::Value* function_emitter::find_contract(llvm::Value* tables, type_symbol target) {
        constexpr auto name = ".jvav.find.contract";
        auto* fn = module.getFunction(name);
        if (!fn) {
            auto& context = module.getContext();
            llvm::IRBuilder<> ir(context);
            auto* ptr = ir.getPtrTy();
            auto* signature = llvm::FunctionType::get(ptr, { ptr, ptr }, false);
            fn = llvm::Function::Create(signature, llvm::GlobalValue::InternalLinkage, name, module);
            auto* start = llvm::BasicBlock::Create(context, "entry", fn);
            auto* loop = llvm::BasicBlock::Create(context, "table", fn);
            auto* test = llvm::BasicBlock::Create(context, "test", fn);
            auto* found = llvm::BasicBlock::Create(context, "found", fn);
            auto* missing = llvm::BasicBlock::Create(context, "missing", fn);
            ir.SetInsertPoint(start);
            auto* first = fn->getArg(0);
            ir.CreateCondBr(ir.CreateIsNull(first), missing, loop);
            ir.SetInsertPoint(loop);
            auto* cursor = ir.CreatePHI(ptr, 2);
            cursor->addIncoming(first, start);
            auto* table = ir.CreateLoad(ptr, cursor);
            ir.CreateCondBr(ir.CreateIsNull(table), missing, test);
            ir.SetInsertPoint(test);
            auto* tag = ir.CreateLoad(ptr, table);
            auto* equal = ir.CreateCall(compare_identities(module), { tag, fn->getArg(1) });
            cursor->addIncoming(ir.CreateConstGEP1_64(ptr, cursor, 1), test);
            ir.CreateCondBr(equal, found, loop);
            ir.SetInsertPoint(missing);
            ir.CreateRet(llvm::ConstantPointerNull::get(ptr));
            ir.SetInsertPoint(found);
            ir.CreateRet(table);
        }
        return builder.CreateCall(fn, { tables, type_identity(target) });
    }

    llvm::Constant* function_emitter::type_identity(type_symbol type) {
        const auto key = type_key(compilation).encode(type);
        const auto name = ".jvav.type." + llvm::toHex(key);
        if (auto* existing = module.getNamedGlobal(name)) return existing;
        auto* data = llvm::ConstantDataArray::getString(builder.getContext(), key, false);
        auto* identity = llvm::ConstantStruct::getAnon({ builder.getInt64(llvm::xxh3_64bits(key)), builder.getInt64(key.size()), data });
        const auto linkage = local_environment(compilation, type) ? llvm::GlobalValue::InternalLinkage : llvm::GlobalValue::LinkOnceODRLinkage;
        return new llvm::GlobalVariable(module, identity->getType(), true, linkage, identity, name);
    }

    llvm::Value* function_emitter::same_identity(llvm::Value* actual, type_symbol expected) {
        if (local_environment(compilation, expected)) return builder.CreateICmpEQ(actual, type_identity(expected));
        return builder.CreateCall(compare_identities(module), { actual, type_identity(expected) });
    }
} // namespace mamba::codegen
