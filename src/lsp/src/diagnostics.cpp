#include <analysis.h>
#include <code_analysis/parser/syntax_children.h>

#include <algorithm>
#include <stdexcept>
#include <unordered_set>

namespace jvav {
    using namespace mamba;

    namespace {
        enum class level { warning = 2, information = 3, hint = 4 };
        enum class tag { none, unnecessary, deprecated };

        bool simple_value(type_symbol type) {
            return is_integer(type) || is_floating(type) || type == type_symbol::boolean || is_enum_type(type);
        }

        std::optional<std::string_view> deprecation(std::string_view docs) {
            constexpr std::string_view marker = "@deprecated";
            if (!docs.contains(marker)) return {};
            while (!docs.empty()) {
                auto line = docs.substr(0, docs.find_first_of("\r\n"));
                docs.remove_prefix(std::min(docs.size(), line.size() + 1));
                line.remove_prefix(std::min(line.size(), line.find_first_not_of(" \t*")));
                line = line.substr(0, line.find_last_not_of(" \t") + 1);
                if (line.starts_with(marker)) {
                    auto reason = line.substr(marker.size());
                    if (reason.empty() || reason.front() == ' ' || reason.front() == '\t') {
                        reason.remove_prefix(std::min(reason.size(), reason.find_first_not_of(" \t")));
                        return reason;
                    }
                }
            }
            return {};
        }
    }

    class analysis::editor_diagnostics {
    public:
        editor_diagnostics(const analysis& project, std::size_t index, json::array& result)
            : project(project), index(index), result(result), context(project.context), unit(context.files[index]),
              tree(unit.syntax.tree), text(*project.files[index].text), chinese(project.instructions.chinese),
              usage(unit.symbols.size()), sites(project.diagnostic_sites[index]) {}

        void collect() {
            index_operations();
            collect_references();
            check_imports();
            check_declarations();
            check_expressions();
            check_writes();
        }

    private:
        const analysis& project;
        std::size_t index;
        json::array& result;
        const compilation_context& context;
        const compilation_unit_result& unit;
        const syntax_tree& tree;
        std::string_view text;
        bool chinese;

        struct uses {
            bool read = false;
            bool written = false;
            bool escaped = false;
        };
        std::vector<uses> usage;
        std::vector<diagnostic_site>& sites;
        std::unordered_set<std::size_t> write_targets, statements, globals, referenced_functions;
        std::set<std::string_view> used_spaces, unresolved_calls;
        std::map<std::pair<std::size_t, std::size_t>, std::optional<std::string_view>> deprecated;

        bool report(source_span span, level severity, std::string_view code, std::string_view message, tag marking = tag::none, std::optional<node_id> node = {}) {
            if (severity == level::warning && unit.syntax.suppresses(span, code)) return false;
            sites.push_back({span, code, node});
            json::object item{{"range", project.range(index, span)}, {"source", "Jvav"}, {"code", code},
                              {"severity", static_cast<int>(severity)}, {"message", message}};
            if (marking != tag::none) item["tags"] = json::array{static_cast<int>(marking)};
            result.emplace_back(std::move(item));
            return true;
        }

        node_id ungroup(node_id id) const {
            while (const auto* group = std::get_if<parenthesized_expression>(&tree[id].value)) id = group->expression;
            return id;
        }

        std::optional<std::size_t> local(node_id id) const {
            const auto binding = unit.binding_for(ungroup(id));
            if (!binding || binding->file_index != index) return {};
            return binding->index;
        }

        void escape(node_id id) {
            if (const auto slot = local(id)) usage[*slot].escaped = true;
        }

        void index_operations() {
            for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members)
                if (std::holds_alternative<variable_declaration>(tree[member].value)) globals.insert(member.index);
            for (const auto& [owner, graph] : unit.control_flow) {
                if (owner > tree.root.index) continue;
                for (const auto& block : graph.blocks)
                    if (block.reachable)
                        for (auto operation : block.operations) statements.insert(operation.index);
            }
            for (std::size_t i = 0; i < tree.root.index; ++i) {
                const auto& node = tree.nodes[i];
                if (node.ref_prefix || node.move_prefix) escape({i});
                if (const auto* assign = std::get_if<assignment_expression>(&node.value)) {
                    const auto target = ungroup(assign->target);
                    if (const auto slot = local(target)) usage[*slot].written = true;
                    if (assign->operation == token_kind::equals && std::holds_alternative<name_expression>(tree[target].value))
                        write_targets.insert(target.index);
                } else if (const auto* op = std::get_if<unary_expression>(&node.value)) {
                    if (op->operation == token_kind::ampersand) escape(op->operand);
                } else if (const auto* var = std::get_if<variable_declaration>(&node.value)) {
                    if (var->explicit_alias) escape(var->initializer);
                } else if (const auto* code = std::get_if<assembly_expression>(&node.value)) {
                    used_spaces.insert(assembly_namespace(code->target));
                } else if (const auto* call = std::get_if<call_expression>(&node.value)) {
                    const auto id = unit.binding_for({i});
                    const auto* fn = id ? std::get_if<function_symbol>(&context[*id].value) : nullptr;
                    if (!fn) {
                        // A template body may not have a selected overload yet.
                        if (call->name.length) unresolved_calls.insert(short_name(call->name.text(text)));
                        continue;
                    }
                    const auto& declaration = context.function_syntax(*id);
                    for (std::size_t j = 0; j < call->arguments.size(); ++j) {
                        const auto position = declaration.parameter_index(j);
                        if (position >= fn->parameters.size()) break;
                        const auto& p = std::get<parameter_symbol>(context[fn->parameters[position]].value);
                        if (p.borrow == borrow_kind::mut || p.reference) escape(call->arguments[j]);
                    }
                }
            }
        }

        void use_function(symbol_id id, source_span site) {
            const auto origin = context.function_source(id);
            if (origin.file_index != index) return;
            const auto span = tree.nodes[origin.node_index].span;
            // Recursion alone does not give a private function a caller.
            if (site.offset < span.offset || site.offset >= span.offset + span.length)
                referenced_functions.insert(origin.node_index);
        }

        void collect_references() {
            for (const auto& [node, binding] : unit.bindings) {
                const auto& syntax = tree[node_id{node}];
                if (std::holds_alternative<variable_declaration>(syntax.value) ||
                    std::holds_alternative<function_declaration>(syntax.value)) continue;
                const auto id = project.source_binding(binding);
                if (std::holds_alternative<function_symbol>(context[id].value)) {
                    use_function(id, syntax.span);
                    if (id.file_index != index) used_spaces.insert(context.files[id.file_index].scope.name);
                } else if (id.file_index == index && !write_targets.contains(node)) {
                    usage[id.index].read = true;
                }
            }
            for (const auto& [node, id] : unit.function_addresses) use_function(id, tree[node_id{node}].span);
            for (const auto& [node, call] : unit.indirect_calls)
                if (call.binding && call.binding->file_index == index) usage[call.binding->index].read = true;
            auto indirect_uses = [&](const auto& operands) {
                for (const auto& [site, binding] : operands) {
                    const auto id = project.source_binding(binding);
                    if (id.file_index != index) continue;
                    usage[id.index].read = true;
                    usage[id.index].escaped = true;
                }
            };
            indirect_uses(project.files[index].capture_sources);
            indirect_uses(unit.instruction_slots);
            indirect_uses(unit.instruction_values);
            for (const auto& [node, scope] : unit.query_scopes) indirect_uses(scope);
            for (const auto& name : project.files[index].names) {
                if (name.declaration) continue;
                reference(name.target, name.span);
                for (const auto& selection : name.selections) reference(selection, name.span, false);
            }
        }

        void reference(const name_target& target, source_span site, bool check_deprecation = true) {
            auto check_docs = [&](std::size_t file, source_span declaration) {
                if (!check_deprecation || !declaration.length || (declaration.offset == site.offset && file == index)) return;
                auto [entry, inserted] = deprecated.try_emplace(std::pair{file, declaration.offset});
                if (inserted) entry->second = deprecation(project.documentation_body(file, declaration));
                if (!entry->second) return;
                std::string detail = chinese ? "此 API 已弃用" : "This API is deprecated";
                if (!entry->second->empty()) {
                    detail += chinese ? "。" : ". ";
                    detail += *entry->second;
                }
                if (report(site, level::warning, "deprecated", detail, tag::deprecated)) sites.back().deprecation = *entry->second;
            };
            auto declaration = [&](template_source source) {
                if (source.file_index != index) used_spaces.insert(context.files[source.file_index].scope.name);
                check_docs(source.file_index, project.definition(source).span);
            };
            auto type_reference = [&](type_symbol type) {
                while (has_array_storage(type) || is_fixed_array(type) || is_pointer(type))
                    type = has_array_storage(type) ? element_type(type) : is_fixed_array(type) ? fixed_element(type) : pointee(type);
                if (is_native_type(type)) {
                    const auto& record = context.declarations.native_definition(type);
                    if (!record.object && !record.closure_environment && record.file_index < context.files.size())
                        declaration({record.file_index, record.node_index});
                } else if (is_enum_type(type)) {
                    const auto& entry = context.declarations.definition(type);
                    declaration({entry.file_index, entry.node_index});
                } else if (is_distinct_type(type)) {
                    const auto& entry = context.declarations.distinct_definition(type);
                    declaration({entry.file_index, entry.node_index});
                }
            };
            if (const auto* id = std::get_if<symbol_id>(&target)) {
                const auto& value = context[*id].value;
                if (std::holds_alternative<function_symbol>(value)) {
                    use_function(*id, site);
                    declaration(context.function_source(*id));
                } else if (const auto* var = std::get_if<variable_symbol>(&value)) {
                    if (id->file_index != index || globals.contains(var->declaration.index))
                        declaration({id->file_index, var->declaration.index});
                }
            } else if (const auto* type = std::get_if<type_symbol>(&target)) {
                type_reference(*type);
            } else if (const auto* member = std::get_if<enum_member>(&target)) {
                const auto& entry = context.declarations.definition(member->type);
                used_spaces.insert(context.files[entry.file_index].scope.name);
            } else if (const auto* scalar = std::get_if<scalar_name>(&target)) {
                const auto& entry = context.declarations.scalars.at(scalar->index);
                declaration({entry.file_index, entry.node_index});
            } else if (const auto* origin = std::get_if<template_source>(&target)) {
                if (origin->file_index == index) referenced_functions.insert(origin->node_index);
                declaration(*origin);
            } else if (const auto* name = std::get_if<binding_name>(&target)) {
                used_spaces.insert(context.files[name->file_index].scope.name);
            } else if (const auto* field = std::get_if<field_name>(&target)) {
                const auto& record = std::get<native_type_declaration>(project.definition(field->owner).value);
                const auto& member = field->declaration(record);
                // Selecting a field through a value does not require importing its type.
                check_docs(field->owner.file_index, member.name);
            }
        }

        void check_imports() {
            std::set<std::string> seen;
            for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* directive = std::get_if<namespace_directive>(&tree[member].value);
                if (!directive || !directive->is_import) continue;
                const auto space = path_name(directive->name.text(text));
                // Header imports can link libraries or contribute macros without a named use.
                if (native_namespace(space)) continue;
                if (!seen.insert(space).second || space == unit.scope.name) {
                    report(tree[member].span, level::hint, "redundant-import",
                           chinese ? "此处无需重复导入该命名空间" : "This namespace is already in scope", tag::unnecessary);
                    continue;
                }
                if (used_spaces.contains(space)) continue;
                // Calls in a generic definition can be deferred until instantiation.
                const bool pending = std::ranges::any_of(unresolved_calls, [&](auto name) {
                    const auto key = qualify(space, name);
                    return context.functions.contains(key) || context.declarations.types.contains(key) ||
                        project.record_templates.contains(key);
                });
                if (!pending)
                    report(tree[member].span, level::warning, "unused-import",
                           chinese ? "未使用此导入" : "Unused import", tag::unnecessary);
            }
        }

        void check_declarations() {
            bool check_other_files = false;
            for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* fn = std::get_if<function_declaration>(&tree[member].value);
                if (fn && fn->visibility == member_visibility::private_ && !fn->friends.empty()) check_other_files = true;
            }
            // A friend can call a private member from another file.
            if (check_other_files) {
                for (std::size_t i = 0; i < context.files.size(); ++i) {
                    if (i == index || project.files[i].index_only) continue;
                    auto remember = [&](symbol_id id) {
                        if (id.file_index == index && std::holds_alternative<function_symbol>(context[id].value))
                            referenced_functions.insert(context.function_source(id).node_index);
                    };
                    for (const auto& [node, id] : context.files[i].bindings) remember(id);
                    for (const auto& [node, id] : context.files[i].function_addresses) remember(id);
                }
            }
            for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                if (member.index >= tree.root.index) continue;
                const auto* fn = std::get_if<function_declaration>(&tree[member].value);
                if (!fn || (!fn->contracts.file_private && fn->visibility != member_visibility::private_) ||
                    !fn->body() || fn->external() || fn->is_lambda || fn->template_origin || fn->destructor ||
                    fn->constructor != constructor_kind::none || !fn->accessor_name.empty() || !fn->machine_target.empty() ||
                    fn->overloaded_operator != token_kind::bad_token || fn->modifiers.dispatch() ||
                    !fn->name.length || fn->name.text(text) == "main" || unit.annotations.contains(fn->name.offset) ||
                    unit.native_symbols.contains(fn->name.offset) || referenced_functions.contains(member.index) ||
                    unresolved_calls.contains(fn->name.text(text))) continue;
                if (const auto id = unit.binding_for(member); id && unit.address_arguments.contains(id->index)) continue;
                report(fn->name, level::warning, "unused-private-function",
                       chinese ? "未使用此私有函数" : "Unused private function", tag::unnecessary, member);
            }
            for (std::size_t i = 0; i < unit.symbols.size(); ++i) {
                const auto& item = unit.symbols[i];
                if (!item.name_span.length || project.hidden_local({index, i}) || item.name == "this" ||
                    item.name.starts_with('_') || item.name != item.name_span.text(text)) continue;
                if (const auto* var = std::get_if<variable_symbol>(&item.value)) check_variable(i, item, *var);
                else if (const auto* param = std::get_if<parameter_symbol>(&item.value)) check_parameter(i, item, *param);
            }
        }

        void check_parameter(std::size_t i, const symbol& item, const parameter_symbol& param) {
            if (usage[i].read || usage[i].written || project.files[index].capture_sources.contains(i)) return;
            const auto& owner = std::get<function_symbol>(context[param.function].value);
            const auto& fn = context.function_syntax(param.function);
            if (owner.declaration.index >= tree.root.index || owner.default_inputs || !fn.body() || fn.external() ||
                fn.constructor != constructor_kind::none || fn.template_origin || !fn.patterns.empty() || fn.naked ||
                fn.modifiers.dispatch() || !fn.machine_target.empty() || !fn.accessor_name.empty() ||
                instruction_body(context, param.function)) return;
            const auto& contracts = fn.contracts;
            if (!contracts.conditions.empty() || !contracts.memory.empty() || !contracts.ownership.empty() ||
                !contracts.result_sources.parameters.empty()) {
                const auto position = static_cast<std::size_t>(std::ranges::find(owner.parameters, symbol_id{index, i}) - owner.parameters.begin());
                auto refers = [&](const auto& term) {
                    const auto* slot = std::get_if<std::size_t>(&term);
                    return slot && *slot == position;
                };
                for (const auto& condition : contracts.conditions)
                    if (refers(condition.left) || refers(condition.right) ||
                        (condition.guard && condition.guard->parameter == position)) return;
                for (const auto& requirement : contracts.memory)
                    if (requirement.pointer == position || requirement.other == position || refers(requirement.extent)) return;
                if (std::ranges::contains(contracts.ownership, position, &ownership_contract::parameter) ||
                    std::ranges::contains(contracts.result_sources.parameters, position) ||
                    contracts.result_sources.condition == position) return;
            }
            report_unused_parameter(item.name_span);
        }

        void report_unused_parameter(source_span name) {
            report(name, level::warning, "unused-parameter",
                   chinese ? "未使用此参数，可在名称前加下划线表示有意保留" :
                             "Unused parameter. Prefix its name with '_' if intentional", tag::unnecessary);
        }

        void check_variable(std::size_t i, const symbol& item, const variable_symbol& var) {
            if (var.declaration.index >= tree.root.index) return;
            const auto& node = tree[var.declaration];
            const auto* decl = std::get_if<variable_declaration>(&node.value);
            if (!decl || decl->ignored_binding || decl->binding_source || decl->constructing || decl->match_receiver ||
                (globals.contains(var.declaration.index) && decl->requires_constant) ||
                unit.native_symbols.contains(item.name_span.offset) || unit.annotations.contains(item.name_span.offset)) return;
            if (const auto previous = unit.shadowed.find(i); previous != unit.shadowed.end()) {
                const auto id = previous->second;
                const auto& hidden = context[id];
                if (!project.hidden_local(id) && !std::holds_alternative<function_symbol>(hidden.value)) {
                    report(item.name_span, level::information, "shadowing",
                        chinese ? "此声明遮蔽了同名变量或参数" : "This declaration shadows an earlier variable or parameter");
                    result.back().as_object()["relatedInformation"] = json::array{json::object{
                        {"location", project.location(id.file_index, hidden.name_span)},
                        {"message", chinese ? "先前的声明" : "Previous declaration"}}};
                }
            }
            const auto& use = usage[i];
            if (use.escaped) return;
            if (!use.read) {
                if (use.written)
                    report(item.name_span, level::warning, "write-only-variable",
                           chinese ? "此变量仅被赋值，从未读取" : "This variable is assigned but never read", tag::unnecessary);
                else if (decl->iteration_parameter)
                    report_unused_parameter(item.name_span);
                else
                    report(item.name_span, level::warning, "unused-variable",
                           chinese ? "未使用此变量" : "Unused variable", tag::unnecessary, var.declaration);
                return;
            }
            if (decl->keyword == token_kind::var_keyword && decl->name.offset >= node.span.offset + 3 &&
                !var.read_only && !var.alias() && !var.reassigned &&
                !use.written && var.type && (simple_value(*var.type) || is_text(*var.type)) && node.span.text(text).starts_with("var"))
                report({node.span.offset, 3}, level::hint, "prefer-val",
                       chinese ? "此变量未被重新赋值，可改用 val" : "This variable is never reassigned. Use val");
        }

        void check_expressions() {
            for (std::size_t i = 0; i < tree.root.index; ++i) {
                const auto& node = tree.nodes[i];
                if (const auto* statement = std::get_if<expression_statement>(&node.value)) {
                    // Value-producing block tails are yielded, not operations.
                    if (!statement->discarded && !statement->requires_constant &&
                        statements.contains(statement->expression.index) && project.effect_free(index, statement->expression))
                        report(tree[statement->expression].span, level::warning, "no-effect",
                               chinese ? "此表达式没有副作用，结果也未使用" : "This expression has no effect", tag::unnecessary, node_id{i});
                } else if (const auto* cast = std::get_if<unary_expression>(&node.value)) {
                    if (cast->operation != token_kind::open_parenthesis || cast->cast != cast_kind::convert) continue;
                    const auto* from = unit.expression_for(cast->operand);
                    const auto* to = unit.expression_for({i});
                    if (!from || !to || from->type != to->type || !simple_value(to->type) || from->scalar != to->scalar ||
                        from->narrowed_from != type_symbol::error || from->conversion != implicit_conversion::identity) continue;
                    const auto input = tree[cast->operand].span;
                    const auto begin = text.find_first_not_of(" \t\r\n", input.offset + input.length);
                    if (begin >= cast->operator_span.offset || !text.substr(begin).starts_with("as")) continue;
                    report({begin, cast->operator_span.offset + cast->operator_span.length - begin}, level::hint,
                           "redundant-cast", chinese ? "转换前后类型相同" : "This cast leaves the type unchanged", tag::unnecessary, node_id{i});
                } else if (const auto* op = std::get_if<binary_expression>(&node.value)) {
                    if ((op->operation != token_kind::double_equals && op->operation != token_kind::bang_equals) ||
                        op->match_label || op->default_equality || !op->operator_span.length) continue;
                    auto other = op->left, literal = op->right;
                    if (!std::holds_alternative<literal_expression>(tree[literal].value)) std::swap(other, literal);
                    const auto* value = std::get_if<literal_expression>(&tree[literal].value);
                    const auto* input = unit.expression_for(other);
                    if (!value || !std::holds_alternative<bool>(value->value) || !input || input->type != type_symbol::boolean ||
                        std::holds_alternative<literal_expression>(tree[other].value)) continue;
                    const bool negate = std::get<bool>(value->value) != (op->operation == token_kind::double_equals);
                    const auto a = tree[literal].span, b = op->operator_span;
                    const auto begin = std::min(a.offset, b.offset), end = std::max(a.offset + a.length, b.offset + b.length);
                    if (negate)
                        report({begin, end - begin}, level::hint, "boolean-comparison",
                               chinese ? "可直接对布尔表达式取反" : "Negate the Boolean expression directly", tag::none, node_id{i});
                    else
                        report({begin, end - begin}, level::hint, "boolean-comparison",
                               chinese ? "可直接使用布尔表达式" : "Use the Boolean expression directly", tag::unnecessary, node_id{i});
                }
            }
        }

        bool track_write(std::size_t i) const {
            const auto& use = usage[i];
            if (!use.read || !use.written || use.escaped) return false;
            const auto& item = unit.symbols[i];
            const auto* var = std::get_if<variable_symbol>(&item.value);
            return var && var->type && simple_value(*var->type) && !var->alias() && !project.hidden_local({index, i}) &&
                !item.name.starts_with('_') && var->declaration.index < tree.root.index && !globals.contains(var->declaration.index);
        }

        void check_writes() {
            if (std::ranges::none_of(usage, [](const auto& use) { return use.read && use.written && !use.escaped; })) return;
            // Only direct writes to local scalar storage kill a previous value.
            // Reads inside a nested expression count even when that expression
            // may be skipped. A conditional write cannot kill the old value.
            struct write_site { source_span span; node_id operation; };
            struct block_uses {
                std::unordered_set<std::size_t> defined, live_in;
                std::unordered_map<std::size_t, write_site> pending;
            };
            std::map<std::size_t, write_site> unused;
            for (const auto& [owner, graph] : unit.control_flow) {
                if (owner > tree.root.index || (owner != tree.root.index && !std::holds_alternative<function_declaration>(tree.nodes[owner].value))) continue;
                if (std::ranges::any_of(graph.blocks, [](const basic_block& block) {
                    return !block.handlers.empty() || !block.expression_exits.empty();
                })) continue;

                std::vector<block_uses> blocks(graph.blocks.size());
                std::vector<std::pair<std::size_t, std::size_t>> live;
                std::vector<node_id> work;
                std::unordered_set<std::size_t> visited;
                for (std::size_t i = 0; i < blocks.size(); ++i) {
                    const auto& block = graph.blocks[i];
                    if (!block.reachable) continue;
                    auto& uses = blocks[i];
                    auto read = [&](node_id root) {
                        // An implicit receiver and a lowered call can share a subtree.
                        visited.clear();
                        work.push_back(root);
                        while (!work.empty()) {
                            const auto id = work.back();
                            work.pop_back();
                            if (!visited.insert(id.index).second) continue;
                            const auto& value = tree[id].value;
                            if (std::holds_alternative<lambda_expression>(value) || std::holds_alternative<function_declaration>(value)) continue;
                            if (const auto symbol = unit.binding_for(id); symbol && symbol->file_index == index && track_write(symbol->index)) {
                                uses.pending.erase(symbol->index);
                                if (!uses.defined.contains(symbol->index) && uses.live_in.insert(symbol->index).second)
                                    live.emplace_back(i, symbol->index);
                            }
                            mamba::detail::visit_children(value, [&](node_id child) { work.push_back(child); });
                        }
                    };
                    for (auto operation : block.operations) {
                        const auto& node = tree[operation];
                        auto target = operation, input = operation;
                        if (const auto* decl = std::get_if<variable_declaration>(&node.value)) {
                            input = decl->initializer;
                        } else if (const auto* assignment = std::get_if<assignment_expression>(&node.value);
                                   assignment && std::holds_alternative<name_expression>(tree[ungroup(assignment->target)].value)) {
                            target = ungroup(assignment->target);
                            if (!write_targets.contains(target.index)) read(target);
                            input = assignment->value;
                        } else {
                            read(operation);
                            continue;
                        }
                        read(input);
                        const auto slot = local(target);
                        if (!slot || !track_write(*slot)) continue;
                        uses.defined.insert(*slot);
                        auto& pending = uses.pending[*slot];
                        if (pending.span.length) unused.emplace(pending.span.offset, pending);
                        pending = {target.index == operation.index ? tree[input].span : tree[target].span, operation};
                    }
                    if (block.yielded) read(*block.yielded);
                    if (const auto* branch = std::get_if<conditional_jump>(&block.terminator)) read(branch->condition);
                    if (const auto* edge = std::get_if<jump>(&block.terminator); edge && edge->folded_condition) read(*edge->folded_condition);
                    if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) read(exit->statement);
                    if (const auto* raised = std::get_if<throw_terminator>(&block.terminator)) read(raised->expression);
                }
                // Follow each incoming read through joins and back edges up to
                // the first definition on each path. One live path suffices.
                while (!live.empty()) {
                    const auto [block, slot] = live.back();
                    live.pop_back();
                    for (auto previous : graph.blocks[block].predecessors) {
                        auto& uses = blocks[previous.index];
                        uses.pending.erase(slot);
                        if (!uses.defined.contains(slot) && uses.live_in.insert(slot).second)
                            live.emplace_back(previous.index, slot);
                    }
                }
                for (const auto& block : blocks)
                    for (const auto& [slot, site] : block.pending) unused.emplace(site.span.offset, site);
            }
            for (const auto& [offset, site] : unused)
                report(site.span, level::warning, "unused-assignment",
                       chinese ? "此次写入的值在被覆盖或离开作用域前未被读取" :
                                 "This value is never read before it is overwritten or goes out of scope", tag::none, site.operation);
        }
    };

    bool analysis::effect_free(std::size_t index, node_id root) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        std::vector<node_id> pending{root};
        while (!pending.empty()) {
            auto id = pending.back();
            while (const auto* group = std::get_if<parenthesized_expression>(&tree[id].value)) id = group->expression;
            pending.pop_back();
            const auto& node = tree[id];
            const auto* value = unit.expression_for(id);
            if (!value || node.move_prefix || node.ref_prefix ||
                value->noreturn || value->throws_bad_cast || value->throws_empty || value->optional_exit) return false;
            if (std::holds_alternative<literal_expression>(node.value)) continue;
            if (!simple_value(value->type)) return false;
            if (std::holds_alternative<name_expression>(node.value)) continue;
            if (const auto* op = std::get_if<unary_expression>(&node.value)) {
                if (op->operation != token_kind::bang && op->operation != token_kind::tilde &&
                    op->operation != token_kind::minus && op->operation != token_kind::plus) return false;
                pending.push_back(op->operand);
            } else if (const auto* op = std::get_if<binary_expression>(&node.value)) {
                if (op->operation == token_kind::slash || op->operation == token_kind::percent ||
                    op->field_placement || op->match_label) return false;
                pending.push_back(op->left);
                pending.push_back(op->right);
            } else return false;
        }
        return true;
    }

    json::array analysis::diagnostics(std::size_t index) const {
        auto result = compiler_diagnostics(index);
        diagnostic_sites[index].clear();
        // An unresolved reference can make both its local and its import look unused.
        if (!files[index].index_only && std::ranges::none_of(result, [](const auto& d) { return d.at("severity") == 1; }))
            editor_diagnostics(*this, index, result).collect();
        return result;
    }

    json::array analysis::preview_diagnostics(std::string_view uri, const document& changed) const {
        const auto it = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (it == files.end() || it->uri != uri || it->index_only) throw std::invalid_argument("Document is not editable");
        const auto index = static_cast<std::size_t>(it - files.begin());
        documents inputs;
        for (const auto& file : files) {
            auto& input = inputs[file.uri];
            input.saved = file.uri == uri ? changed.original() : file.text;
            if (file.uri == uri) input.selected = changed.selected;
            input.project = file.module;
            input.index_only = file.index_only;
            input.signatures = file.signatures;
        }
        // Reuse the current generated header declarations. A preview never
        // invokes a header importer, reloads a project or publishes diagnostics.
        analysis trial(context.files[index].syntax.language);
        trial.headers.text = headers.text;
        trial.headers.calls = headers.calls;
        trial.objc_headers.text = objc_headers.text;
        trial.update(inputs, uri);
        return trial.diagnostics(index);
    }
} // namespace jvav
