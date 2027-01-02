#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/emitter.h>

#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/TargetParser/Triple.h>

#include <algorithm>
#include <filesystem>
#include <limits>

namespace mamba::codegen {
    void record_optimization(llvm_debug_report& report, const llvm::DebugLoc& location, llvm_debug_change change) {
        if (!location || !location.getLine()) return;
        const auto path = std::filesystem::path(location->getDirectory().str()) / location->getFilename().str();
        auto& lines = report.files[path.string()];
        if (change == llvm_debug_change::inlined) lines.insert_or_assign(location.getLine(), change);
        else lines.try_emplace(location.getLine(), change);
    }

    debug_info::debug_info(llvm::Module& module, const compilation_context& compilation, std::size_t index, const std::string& path, bool optimized, exception_breakpoints exceptions) :
        module(module), symbols(module), compilation(compilation), tree(compilation.files[index].syntax.tree), lines(compilation.files[index].syntax.lexical.line_starts), optimized(optimized), exceptions(exceptions) {
        const auto absolute = std::filesystem::absolute(path).lexically_normal();
        file = symbols.createFile(absolute.filename().string(), absolute.parent_path().string());
        module.setSourceFileName(absolute.string());
        module.addModuleFlag(llvm::Module::Warning, "Debug Info Version", llvm::DEBUG_METADATA_VERSION);
        if (llvm::Triple(module.getTargetTriple()).isWindowsMSVCEnvironment())
            module.addModuleFlag(llvm::Module::Warning, "CodeView", 1);
        else
            module.addModuleFlag(llvm::Module::Warning, "Dwarf Version", 4);
        // Use the debugger's C expression evaluator for native Jvav values.
        symbols.createCompileUnit(llvm::dwarf::DW_LANG_C, file, "Mamba (Jvav)", optimized, "", 0);
        index_declarations();
    }

    void debug_info::index_declarations() {
        auto record = [&](node_id id, source_span owner) {
            if (std::holds_alternative<variable_declaration>(tree[id].value))
                scope_ends.emplace(id.index, owner.offset + owner.length);
        };
        for (const auto& node : tree.nodes) {
            if (const auto* block = std::get_if<block_statement>(&node.value)) {
                for (const auto statement : block->statements) record(statement, node.span);
            } else if (const auto* loop = std::get_if<for_statement>(&node.value)) {
                record(loop->initializer, node.span);
            } else if (const auto* selection = std::get_if<match_statement>(&node.value)) {
                for (const auto& arm : selection->arms)
                    for (const auto binding : arm.bindings) record(binding, tree[arm.body].span);
            } else if (const auto* attempt = std::get_if<try_expression>(&node.value)) {
                for (const auto& handler : attempt->handlers)
                    if (handler.binding) record(*handler.binding, tree[handler.body].span);
            }
        }
    }

    llvm::DILocalScope* debug_info::scope_at(std::size_t offset) const {
        const auto next = scopes.upper_bound(offset);
        return next == scopes.begin() ? function : std::prev(next)->second;
    }

    void debug_info::create_scopes(const control_flow_graph& graph) {
        // A debugger can read a stack slot as soon as its scope begins. Make
        // the binding visible after its initializer, until its block ends.
        // The graph can store the join before either arm, so use source order.
        scopes.clear();
        std::vector<node_id> declarations;
        for (const auto& block : graph.blocks) {
            if (!block.reachable) continue;
            for (const auto node : block.operations)
                if (scope_ends.contains(node.index)) declarations.push_back(node);
        }
        std::ranges::sort(declarations, {}, [&](node_id id) { return tree[id].span.offset; });
        for (const auto id : declarations) {
            const auto span = tree[id].span;
            const auto begin = span.offset + span.length;
            const auto end = scope_ends.at(id.index);
            if (begin >= end) continue;
            scopes.try_emplace(end, scope_at(end));
            scopes[begin] = symbols.createLexicalBlock(scope_at(begin), file, line(span.offset), 0);
        }
    }

    unsigned debug_info::line(std::size_t offset) const {
        return static_cast<unsigned>(std::upper_bound(lines.begin(), lines.end(), offset) - lines.begin());
    }

    llvm::DILocation* debug_info::location(source_span span, llvm::DILocalScope* scope) const {
        const auto number = line(span.offset);
        const auto column = span.offset - lines[number - 1] + 1;
        return llvm::DILocation::get(module.getContext(), number, column, scope);
    }

    void debug_info::mark(llvm::IRBuilderBase& builder, source_span span) const {
        builder.SetCurrentDebugLocation(location(span, scope_at(span.offset)));
    }

    namespace {
        constexpr llvm::StringLiteral site_marker = ".jvav.debug.site";
        constexpr llvm::StringLiteral decoder_name = ".jvav.debug.exception";
    }

    llvm::Function* debug_info::exception_hook(llvm::StringRef prefix, source_span span) {
        const auto name = prefix.str() + std::to_string(span.offset);
        auto* hook = llvm::Function::Create(llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()), false), llvm::GlobalValue::InternalLinkage, name, module);
        hook->addFnAttr(llvm::Attribute::NoInline);
        const auto start = line(span.offset);
        auto* type = symbols.createSubroutineType(symbols.getOrCreateTypeArray({nullptr}));
        auto* scope = symbols.createFunction(file, hook->getName(), hook->getName(), file, start, type, start, llvm::DINode::FlagArtificial, llvm::DISubprogram::SPFlagDefinition | llvm::DISubprogram::SPFlagLocalToUnit);
        hook->setSubprogram(scope);
        llvm::IRBuilder<> ir(llvm::BasicBlock::Create(module.getContext(), "entry", hook));
        ir.SetCurrentDebugLocation(location(span, scope));
        // Give LLDB a source-mapped instruction without trapping outside a debugger.
        ir.CreateIntrinsic(llvm::Intrinsic::sideeffect, llvm::ArrayRef<llvm::Type*>{}, {});
        ir.CreateRetVoid();
        return hook;
    }

    void debug_info::enter_catch(llvm::IRBuilder<>& ir, source_span span) {
        if (!span.length || (exceptions != exception_breakpoints::caught && exceptions != exception_breakpoints::selectable)) return;
        llvm::IRBuilderBase::InsertPointGuard guard(ir);
        mark(ir, span);
        ir.CreateCall(exception_hook("__jvav_debug_catch_", span));
    }

    llvm::Value* debug_info::check_failure(llvm::IRBuilder<>& ir, std::int32_t code, source_span span) {
        return record_exception(ir, ir.getInt32(code), span, code, 1, true);
    }

    llvm::Value* debug_info::check_failure(llvm::IRBuilder<>& ir, llvm::Value* code, type_symbol type, source_span span) {
        const auto& definition = compilation.declarations.definition(type);
        return record_exception(ir, code, span, definition.first_exception, definition.members.size(), true);
    }

    llvm::Value* debug_info::raise(llvm::IRBuilder<>& ir, llvm::Value* code, source_span span, std::int32_t first, std::size_t count) {
        return record_exception(ir, code, span, first, count, false);
    }

    llvm::Value* debug_info::record_exception(llvm::IRBuilder<>& ir, llvm::Value* code, source_span span, std::int32_t first, std::size_t count, bool check) {
        if (exceptions == exception_breakpoints::none || exceptions == exception_breakpoints::caught) return code;
        llvm::IRBuilderBase::InsertPointGuard guard(ir);
        mark(ir, span);
        if (exceptions == exception_breakpoints::selectable || exceptions == exception_breakpoints::all || (exceptions == exception_breakpoints::runtime && check))
            ir.CreateCall(exception_hook(check ? "__jvav_debug_check_" : "__jvav_debug_throw_", span));
        if (exceptions != exception_breakpoints::uncaught && exceptions != exception_breakpoints::selectable) return code;
        if (auto* constant = llvm::dyn_cast<llvm::ConstantInt>(code)) {
            first = constant->getSExtValue();
            count = 1;
        }
        auto* i32 = ir.getInt32Ty();
        auto marker = module.getOrInsertFunction(site_marker, i32, i32, i32, i32, ir.getPtrTy());
        return ir.CreateCall(marker, {code, ir.getInt32(first), ir.getInt32(count), exception_hook("__jvav_debug_uncaught_", span)});
    }

    void debug_info::declare_exception_decoder(llvm::Module& module) {
        auto* i32 = llvm::Type::getInt32Ty(module.getContext());
        module.getOrInsertFunction(decoder_name, i32, i32, llvm::Type::getInt1Ty(module.getContext()));
    }

    llvm::Value* debug_info::caught_code(llvm::IRBuilder<>& ir, llvm::Value* status) {
        auto* decode = ir.GetInsertBlock()->getModule()->getFunction(decoder_name);
        return decode ? ir.CreateCall(decode, {status, ir.getFalse()}) : status;
    }

    llvm::Value* debug_info::uncaught_code(llvm::IRBuilder<>& ir, llvm::Value* status) {
        auto& module = *ir.GetInsertBlock()->getModule();
        if (!module.getFunction(site_marker)) return status;
        // The linker drops unused declarations from the worker modules.
        declare_exception_decoder(module);
        auto* entry = ir.GetInsertBlock()->getParent();
        auto* check = ir.GetInsertBlock();
        auto* failed = llvm::BasicBlock::Create(module.getContext(), "failed", entry);
        auto* join = llvm::BasicBlock::Create(module.getContext(), "status", entry);
        ir.CreateCondBr(ir.CreateIsNull(status), join, failed);
        ir.SetInsertPoint(failed);
        auto* code = ir.CreateCall(module.getFunction(decoder_name), {status, ir.getTrue()});
        ir.CreateBr(join);
        ir.SetInsertPoint(join);
        auto* result = ir.CreatePHI(ir.getInt32Ty(), 2);
        result->addIncoming(status, check);
        result->addIncoming(code, failed);
        return result;
    }

    // Exception codes are positive and local to the linked program. Reserve a
    // negative range per site after linking the worker modules. This preserves
    // the separate native cause in calls and suspended tasks, including simultaneous
    // failures with the same enum value. Only handlers and entry points decode.
    void debug_info::link_exception_sites(llvm::Module& module) {
        auto* marker = module.getFunction(site_marker);
        auto* decode = module.getFunction(decoder_name);
        if (!marker || !decode) {
            // A library without a handler or an entry point needs no site IDs.
            for (auto* declaration : {marker, decode}) {
                if (!declaration) continue;
                while (!declaration->use_empty()) {
                    auto* call = llvm::cast<llvm::CallInst>(declaration->user_back());
                    call->replaceAllUsesWith(call->getArgOperand(0));
                    call->eraseFromParent();
                }
                declaration->eraseFromParent();
            }
            return;
        }
        decode->setLinkage(llvm::GlobalValue::InternalLinkage);
        auto block = [&](const char* name) { return llvm::BasicBlock::Create(module.getContext(), name, decode); };
        llvm::IRBuilder<> ir(block("entry"));
        auto* status = decode->getArg(0);
        auto* plain = block("plain");
        auto* lookup = block("lookup");
        ir.CreateCondBr(ir.CreateICmpSLT(status, ir.getInt32(0)), lookup, plain);
        ir.SetInsertPoint(plain);
        ir.CreateRet(status);
        ir.SetInsertPoint(lookup);
        auto* dispatch = ir.CreateSwitch(status, plain);
        std::uint64_t used = 0;
        while (!marker->use_empty()) {
            auto* call = llvm::cast<llvm::CallInst>(marker->user_back());
            auto* code = call->getArgOperand(0);
            auto* first = llvm::cast<llvm::ConstantInt>(call->getArgOperand(1));
            const auto count = llvm::cast<llvm::ConstantInt>(call->getArgOperand(2))->getZExtValue();
            auto* hook = llvm::cast<llvm::Function>(call->getArgOperand(3));
            used += count;
            if (used > std::numeric_limits<std::int32_t>::max()) {
                call->replaceAllUsesWith(code);
                call->eraseFromParent();
                continue;
            }
            auto* base = ir.getInt32(-used);
            llvm::IRBuilder<> origin(call);
            auto* ordinal = origin.CreateSub(code, first);
            auto* tagged = origin.CreateAdd(base, ordinal);
            if (!llvm::isa<llvm::ConstantInt>(code))
                tagged = origin.CreateSelect(origin.CreateICmpULT(ordinal, ir.getInt32(count)), tagged, code);
            call->replaceAllUsesWith(tagged);
            call->eraseFromParent();

            auto* site = block("site");
            if (count == 1) dispatch->addCase(base, site);
            else {
                // A dynamic throw can select any member of a large enum.
                auto* range = block("range");
                ir.SetInsertPoint(range);
                ir.CreateCondBr(ir.CreateICmpULT(ir.CreateSub(status, base), ir.getInt32(count)), site, dispatch->getDefaultDest());
                dispatch->setDefaultDest(range);
            }
            auto* notify = block("uncaught");
            auto* result = block("decoded");
            ir.SetInsertPoint(site);
            ir.CreateCondBr(decode->getArg(1), notify, result);
            ir.SetInsertPoint(notify);
            ir.CreateCall(hook);
            ir.CreateBr(result);
            ir.SetInsertPoint(result);
            ir.CreateRet(ir.CreateAdd(first, ir.CreateSub(status, base)));
        }
        marker->eraseFromParent();
    }

    void debug_info::begin_function(llvm::Function& target, std::optional<symbol_id> id, std::span<const symbol_id> parameters, const control_flow_graph& graph) {
        std::vector<llvm::Metadata*> signature;
        signature.push_back(id ? describe(std::get<function_symbol>(compilation[*id].value).return_type) : nullptr);
        for (const auto parameter : parameters)
            signature.push_back(describe(std::get<parameter_symbol>(compilation[parameter].value).type));

        const auto name = id ? llvm::StringRef(compilation[*id].name) : target.getName();
        const unsigned start = id ? line(compilation[*id].name_span.offset) : 1;
        auto* type = symbols.createSubroutineType(symbols.getOrCreateTypeArray(signature));
        auto flags = llvm::DISubprogram::SPFlagDefinition;
        if (optimized) flags |= llvm::DISubprogram::SPFlagOptimized;
        if (target.hasLocalLinkage()) flags |= llvm::DISubprogram::SPFlagLocalToUnit;
        function = symbols.createFunction(file, name, target.getName(), file, start, type, start, llvm::DINode::FlagPrototyped, flags);
        target.setSubprogram(function);
        create_scopes(graph);
    }

    void debug_info::declare_global(llvm::GlobalVariable& storage, symbol_id id, type_symbol type) {
        const auto& value = compilation[id];
        auto* variable = symbols.createGlobalVariableExpression(file, value.name, storage.getName(), file, line(value.name_span.offset), describe(type), storage.hasLocalLinkage());
        storage.addDebugInfo(variable);
    }

    void debug_info::declare_local(llvm::IRBuilderBase& builder, llvm::Value* storage, symbol_id id, type_symbol type, unsigned argument) {
        const auto& value = compilation[id];
        if (value.is_implicit_local() || !value.name_span.length) return;
        llvm::DILocalScope* scope = function;
        if (const auto* local = std::get_if<variable_symbol>(&value.value)) {
            const auto span = tree[local->declaration].span;
            scope = scope_at(span.offset + span.length);
        }
        auto* site = location(value.name_span, scope);
        auto* variable = argument
            ? symbols.createParameterVariable(function, value.name, argument, file, site->getLine(), describe(type))
            : symbols.createAutoVariable(scope, value.name, file, site->getLine(), describe(type));
        symbols.insertDeclare(storage, variable, symbols.createExpression(), site, builder.GetInsertBlock());
    }

    llvm::DIType* debug_info::describe_record(type_symbol type) {
        const auto& record = compilation.declarations.native_definition(type);
        if (record.incomplete) return symbols.createForwardDecl(llvm::dwarf::DW_TAG_structure_type, record.name, file, file, 0);
        const auto layout = compilation.declarations.layout_of(type);
        auto* description = record.is_union
            ? symbols.createUnionType(file, record.name, file, 0, layout.size * 8, layout.alignment * 8, llvm::DINode::FlagZero, {})
            : symbols.createStructType(file, record.name, file, 0, layout.size * 8, layout.alignment * 8, llvm::DINode::FlagZero, nullptr, {});
        // A field may be a pointer back to this record.
        types.emplace(type, description);
        std::vector<llvm::Metadata*> fields;
        for (std::size_t i = 0; i < record.fields.size(); ++i) {
            const auto& [name, member] = record.fields[i];
            const auto storage = compilation.declarations.layout_of(member);
            const auto offset = record.is_union ? 0 : layout.offsets[i];
            fields.push_back(symbols.createMemberType(description, name, file, 0, storage.size * 8, storage.alignment * 8, offset * 8, llvm::DINode::FlagZero, describe(member)));
        }
        symbols.replaceArrays(description, symbols.getOrCreateArray(fields));
        return description;
    }

    llvm::DIType* debug_info::describe(type_symbol type) {
        if (type == type_symbol::void_type) return nullptr;
        if (auto it = types.find(type); it != types.end()) return it->second;
        const auto name = compilation.declarations.spelling(type);
        const auto pointer_bits = module.getDataLayout().getPointerSizeInBits();
        llvm::DIType* result;
        if (is_integer(type)) {
            const auto encoding = is_unsigned_integer(type) ? llvm::dwarf::DW_ATE_unsigned : llvm::dwarf::DW_ATE_signed;
            result = symbols.createBasicType(name, integer_width(type), encoding);
        } else if (type == type_symbol::boolean) {
            result = symbols.createBasicType(name, 8, llvm::dwarf::DW_ATE_boolean);
        } else if (is_floating(type)) {
            result = symbols.createBasicType(name, stride(type) * 8, llvm::dwarf::DW_ATE_float);
        } else if (is_distinct_type(type)) {
            result = symbols.createTypedef(describe(compilation.declarations.representation(type)), name, file, 0, file);
        } else if (type == type_symbol::exception_type) {
            auto* domain = symbols.createPointerType(describe(type_symbol::integer), pointer_bits);
            auto* descriptor = symbols.createMemberType(file, "descriptor", file, 0, pointer_bits, pointer_bits, 0, llvm::DINode::FlagZero, domain);
            auto* code = symbols.createMemberType(file, "code", file, 0, pointer_bits, pointer_bits, pointer_bits, llvm::DINode::FlagZero, describe(usize_type));
            result = symbols.createStructType(file, name, file, 0, 2 * pointer_bits, pointer_bits, llvm::DINode::FlagZero, nullptr, symbols.getOrCreateArray({ descriptor, code }));
        } else if (is_enum_type(type)) {
            std::vector<llvm::Metadata*> members;
            for (const auto& member : compilation.declarations.definition(type).members)
                members.push_back(symbols.createEnumerator(member, members.size()));
            result = symbols.createEnumerationType(file, name, file, 0, 32, 32, symbols.getOrCreateArray(members), describe(type_symbol::integer));
        } else if (is_struct_type(type)) {
            result = describe_record(type);
        } else if (is_fixed_array(type)) {
            const auto layout = compilation.declarations.layout_of(type);
            auto* range = symbols.getOrCreateSubrange(0, fixed_length(type));
            result = symbols.createArrayType(layout.size * 8, layout.alignment * 8, describe(fixed_element(type)), symbols.getOrCreateArray({ range }));
        } else if (is_string_view(type)) {
            auto* data = symbols.createPointerType(describe(text_unit(type)), pointer_bits);
            auto* pointer = symbols.createMemberType(file, "data", file, 0, pointer_bits, pointer_bits, 0, llvm::DINode::FlagZero, data);
            auto* length = symbols.createMemberType(file, "length", file, 0, pointer_bits, pointer_bits, pointer_bits, llvm::DINode::FlagZero, describe(usize_type));
            result = symbols.createStructType(file, name, file, 0, 2 * pointer_bits, pointer_bits, llvm::DINode::FlagZero, nullptr, symbols.getOrCreateArray({ pointer, length }));
        } else {
            // Pointers and managed references occupy one pointer slot.
            result = symbols.createPointerType(is_pointer(type) ? describe(pointee(type)) : nullptr, pointer_bits, 0, std::nullopt, name);
        }
        types.insert_or_assign(type, result);
        return result;
    }

    void debug_info::finalize() {
        symbols.finalize();
    }
} // namespace mamba::codegen
