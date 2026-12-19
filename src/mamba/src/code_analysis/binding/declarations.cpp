#include <code_analysis/binding/inlining.h>
#include <code_analysis/compilation.h>
#include <messages.h>

#include <code_analysis/parser/parse_members.h>
#include <code_analysis/binding/file_binding.h>

#include <algorithm>
#include <utility>
#include <unordered_set>

namespace mamba::detail {
    namespace {
        void report_duplicate(compilation_unit_result& file, const symbol& declaration) {
            file.binding_diagnostics.push_back({ declaration.name_span, file.syntax.language(msg::duplicate_declaration, declaration.name) });
        }

        void bind_call(compilation_unit_result& file, node_id node, const call_expression& call,
                       symbol_id target, const symbol& declaration) {
            const auto* function = std::get_if<function_symbol>(&declaration.value);
            if (!function) {
                file.binding_diagnostics.push_back({ call.name, file.syntax.language(msg::not_function, declaration.name) });
                return;
            }
            file.bindings.emplace(node.index, target);

            const auto expected = function->parameters.size();
            const auto actual = call.arguments.size();
            if (actual != expected) {
                file.binding_diagnostics.push_back({
                    call.name, file.syntax.language(msg::argument_count, declaration.name, std::to_string(expected), std::to_string(actual))
                });
            }
        }

        class member_binder {
        public:
            member_binder(std::size_t file_index, std::span<const syntax_node> nodes, file_binding& file) :
                file_index(file_index), source(file.semantics.source), nodes(nodes), output(file.semantics.file), file(file) {}

            void bind(node_id member) {
                if (const auto* function = std::get_if<function_declaration>(&nodes[member.index].value)) {
                    bind_function(member, *function);
                } else {
                    bind_statement(member, file.globals);
                }

                const member_range range{ file.next_member_start, member };
                file.next_member_start = member.index + 1;
                if (depends_on_pending_call) {
                    file.deferred_members.push_back(range);
                    return;
                }
                file.analyze_member(nodes, range);
            }

        private:
            std::size_t file_index;
            std::string_view source;
            std::span<const syntax_node> nodes;
            compilation_unit_result& output;
            file_binding& file;
            bool depends_on_pending_call = false;

            type_symbol bind_type(source_span name) {
                if (name.length == 0) {
                    return type_symbol::error; // The parser already diagnosed the missing type.
                }
                const auto spelling = path_name(name.text(source));
                bool ambiguous = false;
                const auto type = file.semantics.context.declarations.resolve(output.scope, spelling, ambiguous);
                if (is_enum_type(type)) output.warn_qualified_name(name, spelling);
                if (type == type_symbol::error) {
                    output.binding_diagnostics.push_back({ name, output.syntax.language(ambiguous ? msg::ambiguous_name : msg::unknown_type, spelling) });
                }
                return type;
            }

            symbol_id add_symbol(source_span name, auto value) {
                const symbol_id id{ file_index, output.symbols.size() };
                output.symbols.push_back({ std::string(name.text(source)), name, std::move(value) });
                return id;
            }

            type_symbol bind_signature_type(source_span name, const function_declaration& function) {
                const auto type = bind_type(name);
                if (function.external() && is_enum_type(type)) {
                    output.binding_diagnostics.push_back({ name, output.syntax.language(msg::external_enum) });
                    return type_symbol::error;
                }
                if (function.external() && type == type_symbol::string) {
                    output.binding_diagnostics.push_back({ name, output.syntax.language(msg::external_string) });
                    return type_symbol::error;
                }
                return type;
            }

            void bind_function(node_id node, const function_declaration& function) {
                if (function.name.length == 0) {
                    return;
                }
                const auto return_type = function.return_type
                    ? bind_signature_type(*function.return_type, function)
                    : type_symbol::void_type;
                const auto id = add_symbol(function.name, function_symbol{ node, return_type, {} });
                output.bindings.emplace(node.index, id);
                const auto name = function.name.text(source);
                output.symbols[id.index].name = qualify(output.scope.name, name);
                if (function.external() && name.starts_with("jvav_rt_")) {
                    output.binding_diagnostics.push_back({ function.name, output.syntax.language(msg::reserved_prefix) });
                }
                const bool declared = file.globals.declare(name, id);
                if (declared) {
                    file.functions.push_back(id);
                } else {
                    report_duplicate(output, output.symbols[id.index]);
                }

                scope parameters(&file.globals);
                auto signature = bind_parameters(id, function, parameters);
                // Parameter declarations can reallocate the symbol vector.
                std::get<function_symbol>(output.symbols[id.index].value).parameters = std::move(signature);
                if (declared) {
                    resolve_forward_calls(name, id);
                }
                if (const auto* body = function.body()) bind_statement(*body, parameters);
            }

            std::vector<symbol_id> bind_parameters(symbol_id function, const function_declaration& declaration, scope& local) {
                std::vector<symbol_id> signature;
                signature.reserve(declaration.parameters.size());
                for (const auto& parameter : declaration.parameters) {
                    auto type = bind_signature_type(parameter.type, declaration);
                    if (type == type_symbol::void_type) {
                        output.binding_diagnostics.push_back({ parameter.type, output.syntax.language(msg::void_parameter) });
                        type = type_symbol::error;
                    }
                    const auto parameter_id = add_symbol(parameter.name, parameter_symbol{ function, type });
                    signature.push_back(parameter_id);
                    if (parameter.name.length != 0 && !local.declare(parameter.name.text(source), parameter_id)) {
                        report_duplicate(output, output.symbols[parameter_id.index]);
                    }
                }
                return signature;
            }

            void resolve_forward_calls(std::string_view name, symbol_id target) {
                const auto pending = file.pending_calls.find(name);
                if (pending == file.pending_calls.end()) {
                    return;
                }
                for (const auto node : pending->second) {
                    const auto& call = std::get<call_expression>(nodes[node.index].value);
                    bind_call(output, node, call, target, output.symbols[target.index]);
                }
                file.pending_calls.erase(pending);
                // The new body may refer to globals initialized by these calls.
                // Finish their types before scanning the body for dependencies.
                if (file.pending_calls.empty()) {
                    file.bind_deferred_members(nodes);
                }
            }

            void bind_variable(node_id node, const variable_declaration& variable, scope& enclosing) {
                // The initializer sees the enclosing scope, not the new variable.
                bind_expression(variable.initializer, enclosing);
                if (variable.name.length == 0) {
                    return;
                }

                std::optional<type_symbol> type;
                if (variable.type) {
                    type = bind_type(*variable.type);
                }

                const bool read_only = variable.keyword == token_kind::let_keyword;
                const auto id = add_symbol(variable.name, variable_symbol{ node, read_only, type });
                output.bindings.emplace(node.index, id);

                // Legacy Mamba diagnoses a second visible variable, even in a nested block.
                const auto name = variable.name.text(source);
                const auto previous = enclosing.lookup(name);
                const bool hides_variable = previous && std::holds_alternative<variable_symbol>(output.symbols[previous->index].value);
                if (hides_variable) {
                    report_duplicate(output, output.symbols[id.index]);
                    return;
                }
                if (!enclosing.declare(name, id)) {
                    report_duplicate(output, output.symbols[id.index]);
                }
            }

            void bind_statement(node_id node, scope& enclosing, std::optional<node_id> enclosing_loop = std::nullopt) {
                const auto& statement = nodes[node.index].value;
                if (const auto* block = std::get_if<block_statement>(&statement)) {
                    scope local(&enclosing);
                    for (const auto child : block->statements) {
                        bind_statement(child, local, enclosing_loop);
                    }
                } else if (const auto* variable = std::get_if<variable_declaration>(&statement)) {
                    bind_variable(node, *variable, enclosing);
                } else if (const auto* branch = std::get_if<if_statement>(&statement)) {
                    bind_expression(branch->condition, enclosing);
                    bind_body(branch->then_branch, enclosing, enclosing_loop);
                    if (branch->else_branch) {
                        bind_body(*branch->else_branch, enclosing, enclosing_loop);
                    }
                } else if (const auto* loop = std::get_if<while_statement>(&statement)) {
                    bind_expression(loop->condition, enclosing);
                    bind_body(loop->body, enclosing, node);
                } else if (const auto* loop = std::get_if<do_while_statement>(&statement)) {
                    bind_body(loop->body, enclosing, node);
                    bind_expression(loop->condition, enclosing);
                } else if (const auto* loop = std::get_if<for_statement>(&statement)) {
                    scope local(&enclosing);
                    bind_statement(loop->initializer, local, enclosing_loop);
                    bind_expression(loop->condition, local);
                    bind_expression(loop->update, local);
                    bind_body(loop->body, local, node);
                } else if (std::holds_alternative<break_statement>(statement) || std::holds_alternative<continue_statement>(statement)) {
                    if (enclosing_loop) {
                        output.loop_targets.emplace(node.index, *enclosing_loop);
                    } else {
                        const auto span = nodes[node.index].span;
                        output.binding_diagnostics.push_back({ span, output.syntax.language(msg::outside_loop, span.text(source)) });
                    }
                } else if (const auto* jump = std::get_if<return_statement>(&statement)) {
                    if (jump->expression) {
                        bind_expression(*jump->expression, enclosing);
                    }
                } else if (const auto* expression = std::get_if<expression_statement>(&statement)) {
                    bind_expression(expression->expression, enclosing);
                }
            }

            void bind_body(node_id body, scope& enclosing, std::optional<node_id> enclosing_loop) {
                // A braced body establishes its own scope in bind_statement.
                if (std::holds_alternative<block_statement>(nodes[body.index].value)) {
                    bind_statement(body, enclosing, enclosing_loop);
                } else {
                    scope local(&enclosing);
                    bind_statement(body, local, enclosing_loop);
                }
            }

            void bind_name(node_id node, const scope& enclosing) {
                const auto span = nodes[node.index].span;
                const auto name = span.text(source);
                const auto id = enclosing.lookup(name);
                if (!id) {
                    output.binding_diagnostics.push_back({ span, output.syntax.language(msg::undeclared_name, name) });
                    return;
                }
                const auto& declaration = output.symbols[id->index];
                if (std::holds_alternative<function_symbol>(declaration.value)) {
                    output.binding_diagnostics.push_back({ span, output.syntax.language(msg::not_variable, declaration.name) });
                    return;
                }
                if (const auto* variable = std::get_if<variable_symbol>(&declaration.value)) {
                    const auto declared_at = variable->declaration.index;
                    if (declared_at < file.next_member_start) {
                        const auto& global = std::get<variable_declaration>(nodes[declared_at].value);
                        if (!output.expression_for(global.initializer)) {
                            depends_on_pending_call = true;
                        }
                    }
                }
                output.bindings.emplace(node.index, *id);
            }

            void bind_expression(node_id root, const scope& enclosing) {
                // Expressions introduce no scopes. Use a work list so a long
                // left-associative chain cannot exhaust the native call stack.
                std::vector<node_id> pending{ root };
                while (!pending.empty()) {
                    const auto node = pending.back();
                    pending.pop_back();
                    const auto& expression = nodes[node.index].value;
                    if (std::holds_alternative<name_expression>(expression)) {
                        bind_name(node, enclosing);
                    } else if (const auto* call = std::get_if<call_expression>(&expression)) {
                        pending.insert(pending.end(), call->arguments.rbegin(), call->arguments.rend());
                        if (call->instruction != instruction_kind::none) continue;
                        const auto name = call->name.text(source);
                        const auto target = enclosing.lookup(name);
                        if (target) {
                            bind_call(output, node, *call, *target, output.symbols[target->index]);
                        } else {
                            file.pending_calls[path_name(name)].push_back(node);
                            depends_on_pending_call = true;
                        }
                    } else if (const auto* group = std::get_if<parenthesized_expression>(&expression)) {
                        pending.push_back(group->expression);
                    } else if (const auto* unary = std::get_if<unary_expression>(&expression)) {
                        pending.push_back(unary->operand);
                    } else if (const auto* binary = std::get_if<binary_expression>(&expression)) {
                        pending.push_back(binary->right);
                        pending.push_back(binary->left);
                    } else if (const auto* assignment = std::get_if<assignment_expression>(&expression)) {
                        pending.push_back(assignment->value);
                        pending.push_back(assignment->target);
                    }
                }
            }
        };
    } // namespace

    // Continue streaming until the first member that needs the cross-file
    // type index. Later members may depend on the globals it introduces.
    void file_binding::bind_parsed_member(std::size_t index, node_id member, std::span<const syntax_node> nodes) {
        if (waiting_for_types) return;
        auto needs_lookup = [&](source_span name) { return lookup_type(name.text(semantics.source)) == type_symbol::error; };
        for (const auto& node : nodes.subspan(next_member_start, member.index + 1 - next_member_start)) {
            const auto& value = node.value;
            if (const auto* function = std::get_if<function_declaration>(&value)) {
                waiting_for_types = (function->return_type && needs_lookup(*function->return_type)) ||
                    std::ranges::any_of(function->parameters, needs_lookup, &parameter::type);
            } else if (const auto* variable = std::get_if<variable_declaration>(&value)) {
                waiting_for_types = variable->type && needs_lookup(*variable->type);
            } else {
                waiting_for_types = std::holds_alternative<namespace_directive>(value) ||
                    std::holds_alternative<enum_declaration>(value) || std::holds_alternative<qualified_name_expression>(value);
            }
            if (waiting_for_types) return;
        }
        member_binder(index, nodes, *this).bind(member);
    }

    void file_binding::bind_remaining(std::size_t index) {
        auto& file = semantics.file;
        const auto& tree = file.syntax.tree;
        const auto& declarations = semantics.context.declarations;
        auto report = [&](source_span span, message_id<1> message) {
            file.binding_diagnostics.push_back({ span, file.syntax.language(message, span.text(semantics.source)) });
        };
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            if (node.index < next_member_start) continue;
            const auto& value = tree[node].value;
            if (const auto* directive = std::get_if<namespace_directive>(&value)) {
                auto path = path_name(directive->name.text(semantics.source));
                if (!directive->is_import) {
                    file.scope.name = std::move(path);
                } else if (!declarations.namespaces.contains(path)) {
                    if (!path.empty()) report(directive->name, msg::unknown_namespace);
                } else if (!std::ranges::contains(file.scope.imports, path)) {
                    file.scope.imports.push_back(std::move(path));
                }
            } else if (const auto* decl = std::get_if<enum_declaration>(&value)) {
                if (decl->name.length) {
                    const auto name = decl->name.text(semantics.source);
                    const auto type = declarations.types.at(qualify(file.scope.name, name));
                    const auto& first = declarations.definition(type);
                    if (first.file_index != index || first.node_index != node.index || lookup_type(name) != type_symbol::error) {
                        report(decl->name, msg::duplicate_declaration);
                    }
                }
                std::unordered_set<std::string_view> members;
                for (const auto span : decl->members) {
                    if (!members.insert(span.text(semantics.source)).second) report(span, msg::duplicate_declaration);
                }
            } else {
                member_binder(index, tree.nodes, *this).bind(node);
                continue;
            }
            next_member_start = node.index + 1;
        }
    }

    // Input order determines the first declaration, regardless of worker order.
    void publish_functions(compilation_context& context, std::span<const symbol_id> functions, bool diagnose_duplicates) {
        for (const auto id : functions) {
            const auto& declaration = context[id];
            const bool inserted = context.functions.emplace(declaration.name, id).second;
            if (diagnose_duplicates && (!inserted || context.declarations.types.contains(declaration.name))) {
                report_duplicate(context.files[id.file_index], declaration);
            }
        }
    }

    void file_binding::finish() {
        const auto& context = semantics.context;
        auto& file = semantics.file;
        for (const auto& [name, calls] : pending_calls) {
            bool ambiguous = false;
            const auto target = file.scope.lookup(context.functions, name, ambiguous);
            for (const auto node : calls) {
                const auto& call = std::get<call_expression>(file.syntax.tree[node].value);
                if (target != context.functions.end()) {
                    file.warn_qualified_name(call.name, name);
                    bind_call(file, node, call, target->second, context[target->second]);
                } else {
                    file.binding_diagnostics.push_back({ call.name, file.syntax.language(ambiguous ? msg::ambiguous_name : msg::undeclared_function, name) });
                }
            }
        }
        bind_deferred_members(file.syntax.tree.nodes);
        lower_top_level(file);
    }
} // namespace mamba::detail

namespace mamba {
    void compilation_unit_result::warn_qualified_name(source_span span, std::string_view name) {
        const auto dot = name.rfind('.');
        if (dot == name.npos) return;
        const auto space = name.substr(0, dot);
        auto message = syntax.language(msg::qualified_name, name, name.substr(dot + 1), space);
        binding_diagnostics.push_back({ span, std::move(message), diagnostic_severity::warning });
    }

    bool compilation_context::is_fence_call(symbol_id id) const {
        // A cycle of forwarders has no instruction at its end.
        for (std::size_t depth = 0; depth < functions.size(); ++depth) {
            const auto& signature = std::get<function_symbol>((*this)[id].value);
            if (function_syntax(id).inlining == inline_policy::none) return false;
            const auto* body = function_syntax(id).body();
            if (!body || signature.parameters.size() != 1 || signature.return_type != type_symbol::void_type) return false;

            const auto& file = files[id.file_index];
            const auto& tree = file.syntax.tree;
            const auto& statements = std::get<block_statement>(tree[*body].value).statements;
            if (statements.size() != 1) return false;
            const auto* statement = std::get_if<expression_statement>(&tree[statements.front()].value);
            if (!statement) return false;
            const auto* call = std::get_if<call_expression>(&tree[statement->expression].value);
            if (!call || call->arguments.size() != 1) return false;
            if (file.symbol_for(call->arguments.front()) != signature.parameters.front()) return false;
            if (call->instruction == instruction_kind::fence) return true;
            id = file.symbol_for(statement->expression).value();
        }
        return false;
    }

    compilation_context analyze_sources(std::span<const std::string_view> sources, lexer_options options) {
        return analyze_sources(sources, options, {});
    }

    compilation_context analyze_sources(std::span<const std::string_view> sources, lexer_options options, const language_pack& language) {
        compilation_context context;
        context.files.resize(sources.size());
        std::vector<detail::file_effects> effects(sources.size());
        std::vector<detail::file_binding> bindings;
        bindings.reserve(sources.size());
        for (std::size_t index = 0; index < sources.size(); ++index) {
            // Binding can report an error before the parser publishes the completed file.
            context.files[index].syntax.language = language;
            bindings.emplace_back(detail::file_semantics{ context, context.files[index], sources[index] }, effects[index]);
        }

        auto bind_member = [&](std::size_t index, node_id member, std::span<const syntax_node> nodes) {
            bindings[index].bind_parsed_member(index, member, nodes);
        };
        auto syntax = detail::parse_members(sources, options, bind_member, language);

        for (std::size_t i = 0; i < sources.size(); ++i) {
            context.files[i].syntax = std::move(syntax[i]);
            context.declarations.collect(i, sources[i], context.files[i].syntax.tree);
        }
        for (std::size_t i = 0; i < bindings.size(); ++i) {
            bindings[i].bind_remaining(i);
            detail::publish_functions(context, bindings[i].functions);
        }
        for (auto& binding : bindings) binding.finish();

        detail::plan_inlining(context);
        detail::check_purity(context, effects);
        for (auto& file : context.files) {
            std::ranges::stable_sort(file.binding_diagnostics, {}, [](const auto& diagnostic) {
                return diagnostic.span.offset;
            });
        }
        return context;
    }
} // namespace mamba
