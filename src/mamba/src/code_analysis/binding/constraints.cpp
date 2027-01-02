#include <code_analysis/binding/templates.h>
#include <code_analysis/binding/operators.h>
#include <code_analysis/lexer/lexer.h>
#include <messages.h>
#include "pattern_names.h"

#include <algorithm>

namespace mamba::detail {
    using enum type_symbol;

    namespace {
        void local_value(substitutions& values, std::string_view name, type_symbol type,
                         std::optional<std::size_t> scalar) {
            auto& local = values.values[std::string(name)];
            local = bound_expression{ type, value_category::lvalue };
            local.scalar = scalar;
        }

        void parameters(const file_semantics& owner, substitutions& values, std::span<const parameter> params) {
            for (const auto& p : params) {
                const auto type = parameter_type_name(p, owner.source);
                bool ambiguous = false;
                const auto resolved = values.resolve(owner, type, ambiguous);
                local_value(values, p.name.length ? p.name.text(owner.source) : "this",
                            resolved, values.scalar(owner, type));
            }
        }

        std::string describe(source_span span, std::string_view source) {
            auto text = std::string(span.text(source));
            std::ranges::replace_if(text, [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
            return text;
        }
    }

    void template_registry::collect_concepts(file_binding& binding) {
        auto& owner = binding.semantics;
        owner.templates = this;
        auto& file = owner.file;
        const auto& tree = file.syntax.tree;
        if (tree.concepts.empty() && tree.interfaces.empty()) return;
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            if (const auto* directive = std::get_if<namespace_directive>(&tree[node].value); directive && !directive->is_import)
                file.scope.name = path_name(directive->name.text(owner.source));
        }
        for (const auto& decl : tree.interfaces) {
            const auto name = decl.name.text(owner.source);
            const auto key = qualify(file.scope.name, name);
            std::set<std::string_view> names{ "Self", name };
            auto unique = [&](source_span span) {
                if (!names.insert(span.text(owner.source)).second)
                    file.binding_diagnostics.push_back({ span, file.syntax.language(msg::duplicate_declaration, span.text(owner.source)) });
            };
            for (const auto& p : decl.patterns) {
                unique(p.spelling);
                if ((p.annotation && decl.structural) || p.pack || p.integer_literal || lookup_type(p.spelling.text(owner.source)) != error)
                    file.binding_diagnostics.push_back({ p.spelling, file.syntax.language(msg::concept_parameters, name) });
            }
            for (const auto& p : decl.associated) unique(p.name);
            std::set<std::string> requirements;
            auto check_method = [&](const function_declaration& fn) {
                const auto method = fn.name.text(owner.source);
                const auto offset = static_cast<std::size_t>(fn.interface_default);
                const method_patterns parameters{ owner.source, std::span(fn.patterns).subspan(offset) };
                std::string key = std::string(method) + parameters.signature();
                for (const auto& p : std::span(fn.parameters).subspan(offset)) {
                    key += p.pack ? ":..." : ":";
                    key += parameters.normalize(parameter_type_name(p, owner.source));
                }
                // Default bodies have regular function symbols. Their own
                // overloads, constraints and specializations are checked there.
                if (names.contains(method) || (fn.interface_default ? requirements.contains(key) : !requirements.insert(key).second))
                    file.binding_diagnostics.push_back({ fn.name, file.syntax.language(msg::duplicate_declaration, method) });
                if (fn.interface_default) return;
                auto visible = names;
                for (const auto& p : fn.patterns) {
                    const auto spelling = p.spelling.text(owner.source);
                    if (!p.implicit && (!visible.insert(spelling).second || lookup_type(spelling) != error))
                        file.binding_diagnostics.push_back({ p.spelling, file.syntax.language(msg::template_shadow, spelling) });
                }
            };
            for (const auto& fn : decl.requirements) {
                if (decl.structural) check_method(fn);
                if ((!decl.structural && !fn.patterns.empty()) || fn.is_static || std::ranges::any_of(fn.parameters,
                    [](const auto& p) { return p.inline_block; }))
                    file.binding_diagnostics.push_back({ fn.name, file.syntax.language(msg::invalid_function_modifier) });
            }
            for (const auto id : decl.defaults) {
                const auto& fn = std::get<function_declaration>(tree[id].value);
                if (decl.structural) check_method(fn);
                if (fn.interface_default) {
                    for (const auto& parameter : std::span(fn.patterns).subspan(1)) {
                        if (!parameter.implicit && names.contains(parameter.spelling.text(owner.source)))
                            file.binding_diagnostics.push_back({ parameter.spelling, file.syntax.language(msg::template_shadow, parameter.spelling.text(owner.source)) });
                    }
                }
                const bool block = std::ranges::any_of(fn.parameters, &parameter::inline_block);
                const bool unary = fn.parameters.size() == 2 && fn.parameters.back().inline_block &&
                    std::ranges::any_of(tree.function_types, [&](const auto& type) {
                        return type.span.offset == fn.parameters.back().type.offset && type.parameters.size() == 1;
                    });
                if (fn.is_static || (block && (!unary || fn.unsafe_call || fn.has_constant_parameters() ||
                    fn.parameters.back().borrow != borrow_kind::none || fn.contracts.declares_safety())) ||
                    (decl.structural && std::ranges::any_of(fn.parameters, &parameter::pack)))
                    file.binding_diagnostics.push_back({ fn.name, file.syntax.language(msg::invalid_function_modifier) });
            }
            if ((decl.structural && context.declarations.types.contains(key)) || concepts.contains(key) ||
                !interfaces.emplace(key, interface_entry{ &binding, &decl }).second)
                file.binding_diagnostics.push_back({ decl.name, file.syntax.language(msg::duplicate_declaration, name) });
        }
        for (const auto& decl : tree.concepts) {
            const auto name = decl.name.text(owner.source);
            std::set<std::string_view> names;
            bool valid = !decl.patterns.empty();
            for (const auto& p : decl.patterns) {
                const auto type = p.spelling.text(owner.source);
                valid &= !p.annotation && !p.pack && !p.integer_literal && lookup_type(type) == error &&
                         names.insert(type).second;
            }
            for (const auto& p : decl.parameters) valid &= names.insert(p.name.text(owner.source)).second;
            if (!valid) {
                file.binding_diagnostics.push_back({ decl.name, file.syntax.language(msg::concept_parameters, name) });
                continue;
            }
            if (interfaces.contains(qualify(file.scope.name, name)) ||
                !concepts.emplace(qualify(file.scope.name, name), concept_entry{ &binding, &decl }).second)
                file.binding_diagnostics.push_back({ decl.name, file.syntax.language(msg::duplicate_declaration, name) });
        }
    }

    void template_registry::validate_concepts() {
        // Validate edges even for concepts with no instantiations. Resolution
        // runs after all imports and forward declarations have been collected.
        for (const auto& [path, entry] : interfaces) {
            const auto& decl = *entry.declaration;
            auto& owner = entry.owner->semantics;
            if (decl.structural) {
                // Requirements have no function symbol to register with add_definition.
                for (const auto& method : decl.requirements)
                    for (const auto& parameter : method.patterns)
                        if (parameter.annotation && !parameter.value_parameter)
                            bind_parameter_constraint(owner, parameter, nullptr);
                continue;
            }
            auto& file = owner.file;
            for (const auto& pattern : decl.patterns) {
                if (pattern.direction == variance::invariant) continue;
                const auto parameter = pattern.spelling.text(owner.source);
                // Passing through a contravariant position reverses the sign.
                // A mutable reference or an invariant template requires both.
                auto valid = [&](auto& self, std::string_view name, int position) -> bool {
                    while (name.ends_with('?')) name.remove_suffix(1);
                    if (name == parameter) return position == (pattern.direction == variance::out ? 1 : -1);
                    if (!name.contains(parameter)) return true;
                    if (name.ends_with('*')) return self(self, name.substr(0, name.size() - 1), 0);
                    const bool function = name.starts_with('(');
                    const auto open = function ? 0 : name.find('<');
                    if (open == name.npos) return true;
                    bool ambiguous = false;
                    const auto nested = file.scope.lookup(interfaces, name.substr(0, open), ambiguous);
                    std::size_t start = open + 1, depth = 0, index = 0;
                    for (auto i = start; i < name.size(); ++i) {
                        if (name[i] == '<' || name[i] == '(') { ++depth; continue; }
                        const bool close = name[i] == ')' || (name[i] == '>' && name[i - 1] != '-');
                        if (close && depth) { --depth; continue; }
                        if (depth || (name[i] != ',' && !close)) continue;
                        int direction = function ? -position : 0;
                        if (!function && nested != interfaces.end() && index < nested->second.declaration->patterns.size()) {
                            const auto v = nested->second.declaration->patterns[index].direction;
                            if (v == variance::out) direction = position;
                            if (v == variance::in) direction = -position;
                        }
                        if (!self(self, name.substr(start, i - start), direction)) return false;
                        if (close) return !function || i + 3 >= name.size() || self(self, name.substr(i + 3), position);
                        ++index;
                        start = i + 1;
                    }
                    return true;
                };
                auto check = [&](source_span span, int direction) {
                    if (!valid(valid, path_name(span.text(owner.source)), direction))
                        file.binding_diagnostics.push_back({ span, file.syntax.language(msg::invalid_variance, parameter) });
                };
                auto check_method = [&](const function_declaration& fn) {
                    if (fn.return_type) check(*fn.return_type, fn.result_reference == borrow_kind::mut ? 0 : 1);
                    for (const auto& arg : fn.parameters) if (arg.name.length) check(arg.type, arg.borrow == borrow_kind::mut ? 0 : -1);
                };
                for (auto base : decl.bases) check(base, 1);
                for (const auto& requirement : decl.requirements) check_method(requirement);
                for (auto id : decl.defaults) check_method(std::get<function_declaration>(file.syntax.tree[id].value));
            }
        }
        std::set<const concept_declaration*> done;
        auto visit = [&](auto&& self, const concept_entry& entry) -> bool {
            const auto* decl = entry.declaration;
            if (done.contains(decl)) return !invalid_concepts.contains(decl);
            auto& owner = entry.owner->semantics;
            checking.push_back(decl);
            auto walk = [&](auto&& recurse, const constraint_expression& expr) -> bool {
                if (expr.application.length) {
                    const auto text = path_name(expr.application.text(owner.source));
                    const auto name = text.substr(0, text.find('<'));
                    bool ambiguous = false;
                    if (expr.subject.length && owner.file.scope.lookup(interfaces, name, ambiguous) != interfaces.end()) return true;
                    const auto it = owner.file.scope.lookup(concepts, name, ambiguous);
                    if (it == concepts.end() || ambiguous) {
                        owner.file.binding_diagnostics.push_back({ expr.application, owner.file.syntax.language(
                            ambiguous ? msg::ambiguous_name : msg::unknown_concept, name) });
                        return false;
                    }
                    if (checking.size() >= 64 || std::ranges::contains(checking, it->second.declaration)) {
                        owner.file.binding_diagnostics.push_back({ expr.application, owner.file.syntax.language(msg::concept_cycle, name) });
                        return false;
                    }
                    return self(self, it->second);
                }
                for (const auto& node : expr.nodes)
                    if (node.query && !recurse(recurse, *node.query)) return false;
                return true;
            };
            const auto valid = walk(walk, *decl->condition);
            checking.pop_back();
            done.insert(decl);
            if (!valid) invalid_concepts.insert(decl);
            return valid;
        };
        for (const auto& [name, entry] : concepts) visit(visit, entry);
    }

    bool template_registry::application(file_semantics& owner, const substitutions& values, source_span span,
                                         constraint_check& check) {
        const auto spelling = path_name(span.text(owner.source));
        const auto open = spelling.find('<');
        if (open == spelling.npos || !spelling.ends_with('>')) return false;
        const auto name = spelling.substr(0, open);
        bool ambiguous = false;
        const auto found = owner.file.scope.lookup(concepts, name, ambiguous);
        auto fail = [&](std::string message) {
            check.invalid = true;
            owner.file.binding_diagnostics.push_back({ span, std::move(message) });
            return false;
        };
        const auto& language = owner.file.syntax.language;
        if (ambiguous || found == concepts.end())
            return fail(language(ambiguous ? msg::ambiguous_name : msg::unknown_concept, name));
        const auto& definition = *found->second.declaration;
        if (invalid_concepts.contains(&definition)) {
            check.invalid = true;
            return false;
        }
        if (checking.size() >= 64 || std::ranges::find(checking, &definition) != checking.end())
            return fail(language(msg::concept_cycle, name));
        auto& target = found->second.owner->semantics;
        substitutions inner;
        std::string key = found->first + "<";
        auto args = std::string_view(spelling).substr(open + 1, spelling.size() - open - 2);
        std::size_t n = 0, begin = 0;
        int depth = 0;
        for (std::size_t i = 0; i <= args.size(); ++i) {
            if (i < args.size()) {
                if (args[i] == '<' || args[i] == '(') ++depth;
                if (args[i] == '>' || args[i] == ')') --depth;
                if (args[i] != ',' || depth) continue;
            }
            const auto arg = args.substr(begin, i - begin);
            if (n < definition.patterns.size()) {
                const auto param = definition.patterns[n].spelling.text(target.source);
                const auto type = values.resolve(owner, arg, ambiguous);
                if (type == error || ambiguous) return fail(language(msg::unknown_type, arg));
                inner.types.emplace(param, type);
                if (n) key += ", ";
                if (auto scalar = values.scalar(owner, arg)) {
                    inner.scalars.emplace(param, *scalar);
                    key += context.declarations.scalars[*scalar].name;
                } else key += context.declarations.spelling(type);
            }
            begin = i + 1;
            ++n;
        }
        if (n != definition.patterns.size())
            return fail(language(msg::template_count, name, std::to_string(definition.patterns.size()), std::to_string(n)));
        key += '>';
        checking.push_back(&definition);
        parameters(target, inner, definition.parameters);
        constraint_check nested;
        const bool valid = evaluate(target, inner, *definition.condition, nested);
        checking.pop_back();
        check.invalid |= nested.invalid;
        if (!valid) {
            check.note = std::move(nested.note);
            check.failed = key;
            if (!nested.failed.empty()) check.failed += " (" + nested.failed + ")";
            return false;
        }
        check.terms.insert(key);
        check.terms.insert(nested.terms.begin(), nested.terms.end());
        return true;
    }

    bool template_registry::check_query(file_semantics& owner, node_id node, const substitutions* bindings) {
        const auto& query = *owner.file.syntax.tree[node].query;
        const auto where = owner.file.query_scopes.find(node.index);
        const auto* locals = where == owner.file.query_scopes.end() ? nullptr : &where->second;
        substitutions values;
        if (bindings) {
            values.types = bindings->types;
            values.values = bindings->values;
            values.scalars = bindings->scalars;
            values.view_types = bindings->view_types;
        }
        if (locals) for (const auto& [name, id] : *locals) {
            const auto& sym = context[id];
            if (const auto* p = std::get_if<parameter_symbol>(&sym.value))
                local_value(values, name, p->type, sym.scalar);
            if (const auto* v = std::get_if<variable_symbol>(&sym.value))
                local_value(values, name, v->type.value_or(error), sym.scalar);
        }
        constraint_check check;
        return evaluate(owner, values, query, check, locals);
    }

    bool template_registry::evaluate(file_semantics& owner, const substitutions& values,
                                      const constraint_expression& condition, constraint_check& check,
                                      const compilation_unit_result::query_scope* locals, std::optional<member_range> part) {
        if (condition.subject.length) {
            bool ambiguous = false;
            const auto name = path_name(condition.subject.text(owner.source));
            const auto type = values.resolve(owner, name, ambiguous);
            const auto bound = path_name(condition.application.text(owner.source));
            if (type == error || ambiguous || owner.file.scope.lookup(interfaces, bound.substr(0, bound.find('<')), ambiguous) == interfaces.end()) {
                check.invalid = true;
                const auto span = type == error ? condition.subject : condition.application;
                owner.file.binding_diagnostics.push_back({ span, owner.file.syntax.language(
                    ambiguous ? msg::ambiguous_name : msg::unknown_type, span.text(owner.source)) });
                return false;
            }
            if (!check_interface(owner, values, type, condition.application)) {
                check.failed = describe(condition.span, owner.source);
                return false;
            }
            check.terms.insert(context.declarations.spelling(type) + " is " + bound);
            return true;
        }
        if (condition.application.length) return application(owner, values, condition.application, check);
        if (condition.nodes.empty()) return false;
        // Requirements inspect signatures only. A Boolean constraint needs
        // the value of a call, so select its ordinary template instance.
        compilation_unit_result scratch{};
        scratch.scope = owner.file.scope;
        scratch.syntax.language = owner.file.syntax.language;
        auto& nodes = scratch.syntax.tree.nodes;
        nodes = condition.nodes;
        file_semantics trial{ context, scratch, owner.source };
        trial.templates = this;
        trial.mode = condition.requirements.empty() ? file_semantics::binding_mode::constraint : file_semantics::binding_mode::requirement;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            const auto* call = std::get_if<call_expression>(&nodes[i].value);
            if (!call || call->method || call->instruction != instruction_kind::none) continue;
            const auto name = path_name(call->name.text(owner.source));
            if (locals && locals->contains(name)) continue;
            // A constrained record can appear in a signature before the
            // predicate's file has published its function templates.
            if (!published && !prepare_alias_call(scratch.scope, name)) continue;
            bool ambiguous = false;
            const auto found = context.lookup_call(scratch.scope, name, ambiguous);
            if (ambiguous) continue;
            if (found != context.functions.end()) scratch.bindings.emplace(i, found->second);
            else if (!call->global && !call->static_owner.length && !call->invoke_value && !call->arguments.empty() && !name.contains('.') &&
                     !values.types.contains(name) && !values.record_template(name) && !has_record(scratch.scope, name) &&
                     context.declarations.resolve(scratch.scope, name, ambiguous) == error && !ambiguous)
                trial.pending_adl.insert(i);
        }
        auto bind = [&](std::size_t first, node_id root) -> const bound_expression* {
            scratch.binding_diagnostics.clear();
            trial.bind(nodes, { first, root }, &values);
            owner.associated_lookups.merge(trial.associated_lookups);
            for (const auto& diagnostic : scratch.binding_diagnostics)
                if (diagnostic.severity == diagnostic_severity::error) return nullptr;
            const auto* result = scratch.expression_for(root);
            return result && result->type != error ? result : nullptr;
        };
        auto atom = [&](source_span span) {
            return std::to_string(owner.file.scope.file_index) + "@" + std::to_string(span.offset);
        };
        if (!condition.requirements.empty()) {
            std::size_t begin = 0;
            for (const auto& item : condition.requirements) {
                const auto* result = bind(begin, item.expression);
                begin = item.expression.index + 1;
                bool valid = result != nullptr;
                if (item.type && result) {
                    bool ambiguous = false;
                    const auto type = path_name(item.type->text(owner.source));
                    valid = values.resolve(owner, type, ambiguous) == result->type && !ambiguous &&
                            values.scalar(owner, type) == result->scalar;
                }
                if (!valid) {
                    check.failed = describe(nodes[item.expression.index].span, owner.source);
                    if (item.type) check.failed += ": " + describe(*item.type, owner.source);
                    auto span = nodes[item.expression.index].span;
                    auto reason = check.failed;
                    if (!scratch.binding_diagnostics.empty()) {
                        const auto& cause = scratch.binding_diagnostics.front();
                        span = cause.span;
                        reason = cause.message;
                    } else if (result && item.type) {
                        bool ambiguous = false;
                        const auto annotation = path_name(item.type->text(owner.source));
                        const auto expected = values.resolve(owner, annotation, ambiguous);
                        const auto actual_name = result->scalar ? context.declarations.scalars[*result->scalar].name
                                                                : context.declarations.spelling(result->type);
                        const auto scalar = values.scalar(owner, annotation);
                        const auto expected_name = scalar ? context.declarations.scalars[*scalar].name
                                                          : context.declarations.spelling(expected);
                        reason = expected == error ? scratch.syntax.language(msg::unknown_type, annotation)
                            : scratch.syntax.language(msg::template_conflict, describe(span, owner.source), actual_name, expected_name);
                    }
                    check.note = diagnostic_note{ owner.file.scope.file_index, span, std::move(reason) };
                    return false;
                }
            }
            check.terms.insert(atom(condition.span));
            return true;
        }
        // Only conjunction exposes both operands for overload ordering.
        auto test = [&](auto&& self, std::size_t first, node_id root) -> bool {
            const auto& node = nodes[root.index];
            if (node.query) return evaluate(owner, values, *node.query, check, locals);
            if (const auto* group = std::get_if<parenthesized_expression>(&node.value))
                return self(self, first, group->expression);
            if (const auto* op = std::get_if<binary_expression>(&node.value)) {
                if (op->operation == token_kind::double_ampersand)
                    return self(self, first, op->left) && self(self, op->left.index + 1, op->right);
                if (op->operation == token_kind::double_pipe) {
                    const auto before = check.terms;
                    const bool result = self(self, first, op->left) || self(self, op->left.index + 1, op->right);
                    check.terms = before;
                    check.terms.insert(atom(node.span));
                    return result;
                }
            }
            if (const auto* op = std::get_if<unary_expression>(&node.value); op && op->operation == token_kind::bang) {
                const auto before = check.terms;
                const bool result = !self(self, first, op->operand);
                check.terms = before;
                check.terms.insert(atom(node.span));
                return result && !check.invalid;
            }
            const auto* expression = bind(first, root);
            const auto* value = expression ? std::get_if<bool>(&expression->constant) : nullptr;
            constant_value evaluated;
            if (!value && expression && expression->type == boolean) {
                evaluated = evaluate_constant(scratch, root);
                value = std::get_if<bool>(&evaluated);
            }
            if (!value) {
                check.invalid = true;
                owner.file.binding_diagnostics.push_back({ node.span, owner.file.syntax.language(msg::constraint_bool) });
                return false;
            }
            check.terms.insert(atom(node.span));
            if (!*value) {
                check.failed = describe(node.span, owner.source);
                check.note = diagnostic_note{ owner.file.scope.file_index, node.span, check.failed + " = false" };
            }
            return *value;
        };
        const auto range = part.value_or(member_range{0, {nodes.size() - 1}});
        return test(test, range.first, range.root) && !check.invalid;
    }

    bool template_registry::rejects_receiver(const candidate& form, std::size_t slot, type_argument receiver, std::string_view spelling) {
        if (!form.constrained() || slot >= form.patterns.size()) return false;
        const auto& parameter = form.patterns[slot].parameter;
        auto& owner = form.declaration.owner->semantics;
        substitutions values;
        values.types.emplace(parameter, receiver.type);
        if (receiver.scalar) values.scalars.emplace(parameter, *receiver.scalar);
        local_value(values, "this", receiver.type, receiver.scalar);

        // Share a predicate only within its defining scope and substitution.
        // A different parameter may still make the call legal once typed.
        auto fails = [&](source_span span, auto test) {
            const auto text = span.text(owner.source);
            const auto& fn = context.function_syntax(form.declaration.id);
            const bool dependent = std::visit([&](const auto& tokens) {
                for (std::size_t i = 0; i < tokens.kinds.size(); ++i) {
                    if (tokens.kinds[i] != token_kind::identifier) continue;
                    const auto name = text.substr(tokens.starts[i], tokens.lengths[i]);
                    for (const auto& arg : form.patterns)
                        if (arg.parameter != parameter && arg.parameter == name) return true;
                    for (const auto& arg : fn.parameters)
                        if (arg.name.length && arg.name.text(owner.source) == name) return true;
                }
                return false;
            }, lex({0, text}));
            if (dependent) return false;
            extension_test key{form.declaration.id.file_index, spelling, parameter, text};
            auto& tests = checks->receiver_tests;
            if (const auto it = tests.find(key); it != tests.end()) return it->second;
            constraint_check check;
            const bool rejected = !test(check) && !check.invalid;
            tests.emplace(std::move(key), rejected);
            return rejected;
        };
        for (const auto bound : form.bounds) {
            if (fails(bound, [&](constraint_check& check) { return application(owner, values, bound, check); })) return true;
        }
        for (const auto& [name, bound] : form.interfaces) {
            if (name == parameter && fails(bound, [&](constraint_check&) { return check_interface(owner, values, receiver.type, bound); })) return true;
        }
        if (!form.constraint) return false;
        const auto& condition = *form.constraint;
        if (condition.nodes.empty() || !condition.requirements.empty())
            return fails(condition.span, [&](constraint_check& check) { return evaluate(owner, values, condition, check); });
        // Only a definitely false arm rejects a conjunction. A disjunction
        // remains possible as long as either arm is true or still unknown.
        auto rejected = [&](auto&& self, std::size_t first, node_id root) -> bool {
            const auto& node = condition.nodes[root.index];
            if (const auto* paren = std::get_if<parenthesized_expression>(&node.value))
                return self(self, first, paren->expression);
            if (const auto* op = std::get_if<binary_expression>(&node.value)) {
                if (op->operation == token_kind::double_ampersand)
                    return self(self, first, op->left) || self(self, op->left.index + 1, op->right);
                if (op->operation == token_kind::double_pipe)
                    return self(self, first, op->left) && self(self, op->left.index + 1, op->right);
            }
            return fails(node.span, [&](constraint_check& check) {
                return evaluate(owner, values, condition, check, nullptr, member_range{first, root});
            });
        };
        return rejected(rejected, 0, {condition.nodes.size() - 1});
    }

    bool template_registry::rejects_operation(const candidate& form, type_argument receiver, std::string_view spelling) {
        // Unwritten arguments may determine other parameters. A field read
        // or an operator on the receiver alone still has to bind, regardless
        // of those arguments. Ask the ordinary requires-expression binder.
        auto& owner = form.declaration.owner->semantics;
        const auto& fn = context.function_syntax(form.declaration.id);
        if (!fn.body() || fn.parameters.empty()) return false;
        const auto& tree = owner.file.syntax.tree;
        const auto& first = fn.parameters.front();
        const std::string_view name = first.name.length ? first.name.text(owner.source) : "this";
        const auto body = *fn.body();
        const auto& range = form.declaration.range;
        if (body.index < range.first || body.index >= tree.nodes.size()) return false;
        auto nodes = std::span(tree.nodes).subspan(range.first, body.index + 1 - range.first);
        for (const auto& node : nodes) {
            if (const auto* branch = std::get_if<if_statement>(&node.value); branch && branch->constant_begin) return false;
            if (const auto* var = std::get_if<variable_declaration>(&node.value); var && var->name.text(owner.source) == name) return false;
            if (std::holds_alternative<lambda_expression>(node.value) || std::holds_alternative<pack_iteration>(node.value)) return false;
        }
        substitutions values;
        local_value(values, name, receiver.type, receiver.scalar);
        const auto operand = [&](node_id id) -> const syntax_node& {
            while (const auto* group = std::get_if<parenthesized_expression>(&tree[id].value)) id = group->expression;
            return tree[id];
        };
        const auto is_receiver = [&](const syntax_node& node) {
            return std::holds_alternative<name_expression>(node.value) && node.span.text(owner.source) == name;
        };
        // With one operand still unknown, an ordinary binary operator can
        // use two operands of the known type whenever any pairing works.
        // Pointer offsets and fallback are the asymmetric cases.
        const auto possible_operand = [&](token_kind op, bool left) {
            // The unknown operand may select an asymmetric operator overload.
            if (!context.lookup_operators(owner.file.scope, op, 2, std::span(&receiver.type, 1)).empty()) return true;
            if (is_distinct_type(receiver.type))
                return op == token_kind::double_equals || op == token_kind::bang_equals;
            if (op == token_kind::coalesce) return !left || fallback_type(receiver.type) != error;
            if (bind_binary(op, receiver.type, receiver.type)) return true;
            if (!is_pointer(receiver.type)) return false;
            return left ? bind_binary(op, receiver.type, integer).has_value() : bind_binary(op, integer, receiver.type).has_value();
        };
        for (const auto& node : nodes) {
            if (node.query || node.span.offset < tree[body].span.offset) continue;
            constraint_expression test;
            if (const auto* field = std::get_if<qualified_name_expression>(&node.value)) {
                if (field->path_prefix || field->qualifier.text(owner.source) != name || !field->member.length) continue;
                test.nodes.push_back(node);
            } else if (const auto* unary = std::get_if<unary_expression>(&node.value)) {
                const auto& value = operand(unary->operand);
                if (!is_receiver(value)) continue;
                switch (unary->operation) {
                    case token_kind::plus: case token_kind::minus: case token_kind::tilde: case token_kind::bang:
                        test.nodes = {value, node};
                        std::get<unary_expression>(test.nodes.back().value).operand = {0};
                        break;
                    default: continue;
                }
            } else if (const auto* binary = std::get_if<binary_expression>(&node.value)) {
                const auto& left = operand(binary->left);
                const auto& right = operand(binary->right);
                const bool lhs = is_receiver(left);
                const bool rhs = is_receiver(right);
                if (!lhs && !rhs) continue;
                if (lhs != rhs && !std::holds_alternative<literal_expression>((lhs ? right : left).value)) {
                    if (!possible_operand(binary->operation, lhs)) return true;
                    continue;
                }
                test.nodes = {left, right, node};
                auto& op = std::get<binary_expression>(test.nodes.back().value);
                op.left = {0};
                op.right = {1};
            } else continue;
            test.span = node.span;
            test.requirements.push_back({{test.nodes.size() - 1}, {}});
            extension_test key{form.declaration.id.file_index, spelling, name, test.span.text(owner.source)};
            auto& tests = checks->operations;
            if (const auto it = tests.find(key); it != tests.end()) {
                if (it->second) return true;
                continue;
            }
            constraint_check check;
            const bool rejected = !evaluate(owner, values, test, check) && !check.invalid;
            tests.emplace(std::move(key), rejected);
            if (rejected) return true;
        }
        return false;
    }

    void template_registry::extension_checks::reject(const compilation_context& context, symbol_id id) {
        while (failed.emplace(id.file_index, id.index).second) {
            const auto& sites = context.files[id.file_index].instantiation_sites;
            const auto site = sites.find(id.index);
            if (site == sites.end() || !site->second.parent) break;
            id = *site->second.parent;
        }
    }

    bool template_registry::rejects_extension(std::string_view function, std::string_view receiver) {
        const auto found = families.find(function);
        if (found == families.end() || !found->second.primary) return false;
        if (!checks) {
            checks = std::make_unique<extension_checks>();
            for (const auto& file : context.files) checks->diagnostics.push_back(file.binding_diagnostics.size());
        }
        checks->incomplete = false;
        std::optional<symbol_id> instance;
        const bool rejected = check_extension(found->second, receiver, instance);
        finish_extension_check();
        return !checks->incomplete && (rejected || (instance && checks->rejected(*instance)));
    }

    bool template_registry::check_extension(const family& group, std::string_view receiver, std::optional<symbol_id>& instance) {
        const auto& primary = *group.primary;
        const auto& origin = primary.declaration;
        const auto& fn = context.function_syntax(origin.id);
        if (primary.patterns.empty() || fn.parameters.empty() || fn.parameters.front().pack) return false;
        auto& owner = origin.owner->semantics;
        const bool method = fn.has_receiver();
        const auto name = parameter_type_name(fn.parameters.front(), owner.source);
        bool ambiguous = false;
        type_symbol type;
        if (function_type_spelling(receiver)) {
            // Signature IDs are local to a compilation. Reuse the probe's
            // own interned type, matched by fully resolved spelling.
            if (checks->callbacks.empty()) {
                for (const auto& [signature, id] : context.declarations.signature_types)
                    checks->callbacks.emplace(context.declarations.spelling(id), id);
            }
            const auto found = checks->callbacks.find(receiver);
            if (found == checks->callbacks.end()) return false;
            type = found->second;
        } else if (pointer_spelling(receiver)) type = context.declarations.resolve({}, path_name(receiver), ambiguous);
        else if (receiver.contains('<')) type = record_type(owner, path_name(receiver), nullptr, ambiguous);
        else type = context.declarations.resolve({}, receiver, ambiguous);
        if (ambiguous || type == error || type == void_type || type == null_pointer) return false;
        arguments actual;
        if (origin.receiver_arguments) {
            if (!is_struct_type(type) && !is_class_type(type)) return false;
            const auto& record = context.declarations.native_definition(type);
            const auto& instances = context.files[record.file_index].record_arguments;
            const auto args = instances.find(type);
            if (args == instances.end() || args->second.size() != primary.patterns.size() + origin.fixed_receiver_types.size()) return false;
            actual.resize(primary.patterns.size());
            if (!bind_receiver(actual, origin, args->second)) return true;
        } else if (pointer_spelling(name) || function_type_spelling(name)) {
            const type_deduction deduction{context, owner.file.syntax.tree, owner.source};
            substitutions known;
            for (const auto& param : primary.patterns) {
                auto& argument = actual.emplace_back();
                if (param.pack || param.type != error) continue;
                const auto part = deduction.component(name, type, param.parameter);
                if (!part) continue;
                if (*part == error) return true;
                argument.type = *part;
                known.types.emplace(param.parameter, *part);
            }
            // A matching T in (T) -> bool says nothing about the callback's
            // fixed result. Check the entire substituted signature as well.
            if (is_function_pointer(type)) {
                const auto expected = known.resolve(owner, name, ambiguous);
                if (!ambiguous && is_function_pointer(expected)) {
                    const auto& supplied = context.declarations.signature(type);
                    const auto& required = context.declarations.signature(expected);
                    if (supplied != required) return true;
                }
            }
            if (known.types.size() != primary.patterns.size()) {
                auto excluded = [&](const candidate& form) {
                    for (std::size_t i = 0; i < actual.size(); ++i) {
                        const auto component = actual[i].type;
                        if (component != error && rejects_receiver(form, i, {component}, context.declarations.spelling(component))) return true;
                    }
                    return rejects_operation(form, {type}, receiver);
                };
                return group.specializations.empty() && excluded(primary) && std::ranges::all_of(group.overloads, excluded);
            }
        } else {
            const auto match = std::ranges::find(primary.patterns, name, &pattern::parameter);
            if (match == primary.patterns.end()) return false;
            const auto slot = static_cast<std::size_t>(match - primary.patterns.begin());
            const auto scalar = context.declarations.scalar({}, receiver);
            auto excluded = [&](const candidate& form) {
                return rejects_receiver(form, slot, {type, scalar}, receiver) || rejects_operation(form, {type, scalar}, receiver);
            };
            if (group.specializations.empty() && excluded(primary) && std::ranges::all_of(group.overloads, excluded)) return true;
            if (primary.patterns.size() != 1) return false;
            auto& argument = actual.emplace_back();
            argument.type = type;
            argument.scalar = scalar;
        }

        // The receiver fixes the whole substitution. Select and bind the
        // actual specialization, including its chosen if constexpr branches.
        // This registry belongs exclusively to the speculative session.
        call_expression call{origin.name, {}};
        call.method = method;
        bool rejected = false;
        instance = instantiate_selected(owner, call, origin.id, nullptr, std::move(actual), &rejected);
        return rejected;
    }

    void template_registry::finish_extension_check() {
        bind_pending();
        // One failed substitution must not make the whole source ineligible
        // for constant evaluation when testing the next candidate.
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            auto& diagnostics = context.files[i].binding_diagnostics;
            for (auto j = checks->diagnostics[i]; j < diagnostics.size(); ++j) {
                const auto& diagnostic = diagnostics[j];
                if (checks->incomplete || diagnostic.severity != diagnostic_severity::error) continue;
                if (diagnostic.instance) checks->reject(context, *diagnostic.instance);
            }
            diagnostics.resize(checks->diagnostics[i]);
        }
    }

    bool template_registry::satisfies(const candidate& candidate, const arguments& actual, constraint_check& check, const substitutions* enclosing) {
        if (!candidate.constrained()) return true;
        auto values = enclosing ? *enclosing : substitutions{};
        if (!matches(candidate.patterns, actual, &values)) return false;
        auto& owner = candidate.declaration.owner->semantics;
        if (const auto* block = candidate.declaration.extension; block && block->constraint) {
            if (!evaluate(owner, values, *block->constraint, check)) {
                if (check.failed.empty()) check.failed = describe(block->constraint->span, owner.source);
                return false;
            }
        }
        for (const auto bound : candidate.bounds) if (!application(owner, values, bound, check)) return false;
        for (const auto& [param, bound] : candidate.interfaces) {
            const auto it = values.types.find(param);
            if (it == values.types.end() || !check_interface(owner, values, it->second, bound)) {
                check.failed = param + " is " + describe(bound, owner.source);
                return false;
            }
            check.terms.insert(context.declarations.spelling(it->second) + " is " + path_name(bound.text(owner.source)));
        }
        if (!candidate.constraint) return true;
        const auto& fn = context.function_syntax(candidate.declaration.id);
        parameters(owner, values, fn.parameters);
        if (evaluate(owner, values, *candidate.constraint, check)) return true;
        if (check.failed.empty()) check.failed = describe(candidate.constraint->span, owner.source);
        return false;
    }

    const template_registry::candidate* template_registry::select(const family& group, const arguments& actual,
            constraint_check* failure, std::vector<template_source>* candidates, const substitutions* enclosing) {
        struct match {
            const candidate* form;
            atoms requirements;
        };
        std::vector<match> viable;
        std::vector<template_source> rejected;
        constraint_check reason;
        auto site = [](const candidate& c) {
            return template_source{ c.declaration.id.file_index, c.declaration.range.root.index };
        };
        auto consider = [&](const candidate& form) {
            constraint_check result;
            if (satisfies(form, actual, result, enclosing)) viable.push_back({ &form, std::move(result.terms) });
            else {
                rejected.push_back(site(form));
                if (reason.failed.empty()) reason = std::move(result);
            }
        };
        for (const auto& spec : group.specializations)
            if (matches(spec.patterns, actual)) consider(spec);
        if (viable.empty()) {
            consider(*group.primary);
            for (const auto& overload : group.overloads) consider(overload);
        }
        if (viable.empty()) {
            if (failure) *failure = std::move(reason);
            if (candidates) *candidates = std::move(rejected);
            return nullptr;
        }
        if (viable.size() == 1) return viable.front().form;
        auto stronger = [](const match& a, const match& b) {
            if (!matches(b.form->patterns, a.form->patterns)) return false;
            if (!matches(a.form->patterns, b.form->patterns)) return true;
            return a.requirements.size() > b.requirements.size() &&
                   std::ranges::includes(a.requirements, b.requirements);
        };
        const candidate* best = nullptr;
        for (const auto& form : viable) {
            if (std::ranges::any_of(viable, [&](const match& other) { return stronger(other, form); })) continue;
            if (candidates) candidates->push_back(site(*form.form));
            if (best && !candidates) return nullptr;
            best = form.form;
        }
        return candidates && candidates->size() != 1 ? nullptr : best;
    }

    // Candidate discovery must leave the body uninstantiated. In particular,
    // operators rank the substituted parameters using ordinary call conversions.
    std::optional<template_registry::call_signature> template_registry::probe_signature(file_semantics& caller, const call_expression& call, symbol_id primary, const substitutions* bindings, type_symbol desired) {
        if (probing_calls.size() >= 64 || std::ranges::find(probing_calls, primary) != probing_calls.end()) return {};
        const auto it = families.find(context.template_key(primary));
        if (it == families.end() || !it->second.primary) return {};
        probing_calls.push_back(primary);
        const auto prior = caller.file.binding_diagnostics.size();
        const auto actual = deduce(caller, call, *it->second.primary, bindings, desired);
        // A failed deduction rejects this candidate only.
        caller.file.binding_diagnostics.erase(caller.file.binding_diagnostics.begin() + prior, caller.file.binding_diagnostics.end());
        const auto* chosen = actual ? select(it->second, *actual) : nullptr;
        probing_calls.pop_back();
        if (!chosen) return {};
        substitutions inner;
        if (!matches(chosen->patterns, *actual, &inner)) return {};
        return specialized_signature(chosen->declaration, inner);
    }

    std::optional<template_registry::call_signature> template_registry::specialized_signature(const definition& origin, const substitutions& inner) {
        const auto& owner = origin.owner->semantics;
        const auto& fn = context.function_syntax(origin.id);
        const auto returned = fn.return_type;
        const auto parameters = fn.parameters;
        call_signature signature;
        bool ambiguous = false;
        for (const auto& p : parameters) {
            if (p.pack) {
                for (const auto& value : inner.pack) signature.parameters.push_back({ value.type, value.scalar });
                break;
            }
            const auto name = parameter_type_name(p, owner.source);
            const auto type = inner.resolve(owner, name, ambiguous);
            if (type == error || ambiguous) return {};
            signature.parameters.push_back({ type, inner.scalar(owner, name) });
        }
        if (returned) {
            const auto name = path_name(returned->text(owner.source));
            const auto type = inner.resolve(owner, name, ambiguous);
            if (type == error || ambiguous) return {};
            signature.result = { type, inner.scalar(owner, name) };
        }
        return signature;
    }

    bool template_registry::accepts_probe_arguments(const file_semantics& caller, const call_expression& call, symbol_id primary, const call_signature& signature, std::size_t first) const {
        const auto& declaration = context.function_syntax(primary);
        for (std::size_t i = first; i < signature.parameters.size(); ++i) {
            if (call.uses_default(i)) continue;
            const auto* value = caller.file.expression_for(call.arguments[i]);
            if (!value) return false;
            const auto conversion = value_conversion(context.declarations, value->type, signature.parameters[i].type);
            if (!conversion) return false;
            if (declaration.parameters.empty()) continue;
            const auto& parameter = declaration.parameters[std::min(i, declaration.parameters.size() - 1)];
            // A converted span is a value. It cannot stand in for a directly bound
            // descriptor or a reference to the original slot.
            if (*conversion == implicit_conversion::byte_span && (parameter.borrow != borrow_kind::none || parameter.reference)) return false;
            if (declaration.overloaded_operator == token_kind::bad_token &&
                parameter.reference != caller.file.syntax.tree[call.arguments[i]].ref_prefix) return false;
        }
        return true;
    }

    bound_expression template_registry::probe_call(file_semantics& caller, const call_expression& call, symbol_id primary, const substitutions* bindings, type_symbol desired) {
        const auto signature = probe_signature(caller, call, primary, bindings, desired);
        if (!signature || call.arguments.size() < signature->parameters.size() || !accepts_probe_arguments(caller, call, primary, *signature, 0)) return {};
        bound_expression result{ signature->result.type };
        result.scalar = signature->result.scalar;
        return result;
    }
} // namespace mamba::detail
