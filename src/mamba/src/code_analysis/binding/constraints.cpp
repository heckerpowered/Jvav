#include <code_analysis/binding/templates.h>
#include <code_analysis/binding/operators.h>
#include <messages.h>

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
                if (p.value_type || p.pack || p.integer_literal || lookup_type(p.spelling.text(owner.source)) != error)
                    file.binding_diagnostics.push_back({ p.spelling, file.syntax.language(msg::concept_parameters, name) });
            }
            for (const auto& p : decl.associated) unique(p.name);
            for (const auto& fn : decl.requirements) {
                unique(fn.name);
                if (!fn.patterns.empty() || fn.is_static || std::ranges::any_of(fn.parameters,
                    [](const auto& p) { return p.default_value || p.inline_block; }))
                    file.binding_diagnostics.push_back({ fn.name, file.syntax.language(msg::invalid_function_modifier) });
            }
            for (const auto id : decl.defaults) {
                const auto& fn = std::get<function_declaration>(tree[id].value);
                unique(fn.name);
                const bool block = std::ranges::any_of(fn.parameters, &parameter::inline_block);
                const bool unary = fn.parameters.size() == 2 && fn.parameters.back().inline_block &&
                    std::ranges::any_of(tree.function_types, [&](const auto& type) {
                        return type.span.offset == fn.parameters.back().type.offset && type.parameters.size() == 1;
                    });
                if (fn.is_static || (block && (!unary || fn.unsafe_call || fn.has_constant_parameters() ||
                    fn.parameters.back().borrow != borrow_kind::none || fn.contracts.declares_safety())) ||
                    std::ranges::any_of(fn.parameters, [](const auto& p) { return p.pack || p.default_value; }))
                    file.binding_diagnostics.push_back({ fn.name, file.syntax.language(msg::invalid_function_modifier) });
            }
            if (context.declarations.types.contains(key) || concepts.contains(key) ||
                !interfaces.emplace(key, interface_entry{ &binding, &decl }).second)
                file.binding_diagnostics.push_back({ decl.name, file.syntax.language(msg::duplicate_declaration, name) });
        }
        for (const auto& decl : tree.concepts) {
            const auto name = decl.name.text(owner.source);
            std::set<std::string_view> names;
            bool valid = !decl.patterns.empty();
            for (const auto& p : decl.patterns) {
                const auto type = p.spelling.text(owner.source);
                valid &= !p.value_type && !p.pack && !p.integer_literal && lookup_type(type) == error &&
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
                                      const compilation_unit_result::query_scope* locals) {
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
            bool ambiguous = false;
            const auto found = context.lookup_call(scratch.scope, name, ambiguous);
            if (!ambiguous && found != context.functions.end()) scratch.bindings.emplace(i, found->second);
            if (locals && locals->contains(name)) scratch.bindings.erase(i);
        }
        auto bind = [&](std::size_t first, node_id root) -> const bound_expression* {
            scratch.binding_diagnostics.clear();
            trial.bind(nodes, { first, root }, &values);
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
        return test(test, 0, node_id{ nodes.size() - 1 }) && !check.invalid;
    }

    bool template_registry::satisfies(const candidate& candidate, const arguments& actual, constraint_check& check) {
        if (!candidate.constrained()) return true;
        substitutions values;
        if (!matches(candidate.patterns, actual, &values)) return false;
        auto& owner = candidate.declaration.owner->semantics;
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
            constraint_check* failure, std::vector<template_source>* candidates) {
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
            if (satisfies(form, actual, result)) viable.push_back({ &form, std::move(result.terms) });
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

    bound_expression template_registry::probe_call(file_semantics& caller, const call_expression& call,
                                                   symbol_id primary, const substitutions* bindings) {
        if (probing_calls.size() >= 64 || std::ranges::find(probing_calls, primary) != probing_calls.end()) return {};
        const auto it = families.find(context[primary].name);
        if (it == families.end() || !it->second.primary) return {};
        probing_calls.push_back(primary);
        const auto actual = deduce(caller, call, *it->second.primary, bindings);
        const auto* chosen = actual ? select(it->second, *actual) : nullptr;
        probing_calls.pop_back();
        if (!chosen) return {};
        substitutions inner;
        if (!matches(chosen->patterns, *actual, &inner)) return {};
        const auto& owner = chosen->declaration.owner->semantics;
        const auto& fn = context.function_syntax(chosen->declaration.id);
        bool ambiguous = false;
        for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
            const auto& p = fn.parameters[i];
            if (p.pack) break;
            if (i >= call.arguments.size()) return {};
            if (call.uses_default(i)) continue;
            const auto* value = caller.file.expression_for(call.arguments[i]);
            const auto type = parameter_type_name(p, owner.source);
            const auto expected = inner.resolve(owner, type, ambiguous);
            if (!value || ambiguous || expected == error || !conversion_to(value->type, expected)) return {};
        }
        if (!fn.return_type) return { void_type };
        const auto name = path_name(fn.return_type->text(owner.source));
        bound_expression result{ inner.resolve(owner, name, ambiguous) };
        result.scalar = inner.scalar(owner, name);
        return result;
    }
} // namespace mamba::detail
