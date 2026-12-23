#include <code_generation/llvm/debug_info.h>
#include <code_generation/llvm/emitter.h>

#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/TargetParser/Triple.h>

#include <algorithm>
#include <filesystem>

namespace mamba::codegen {
    void record_optimization(llvm_debug_report& report, const llvm::DebugLoc& location, llvm_debug_change change) {
        if (!location || !location.getLine()) return;
        const auto path = std::filesystem::path(location->getDirectory().str()) / location->getFilename().str();
        auto& lines = report.files[path.string()];
        if (change == llvm_debug_change::inlined) lines.insert_or_assign(location.getLine(), change);
        else lines.try_emplace(location.getLine(), change);
    }

    debug_info::debug_info(llvm::Module& module, const compilation_context& compilation, std::size_t index, const std::string& path, bool optimized) :
        module(module), symbols(module), compilation(compilation), tree(compilation.files[index].syntax.tree), lines(compilation.files[index].syntax.lexical.line_starts), optimized(optimized) {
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
