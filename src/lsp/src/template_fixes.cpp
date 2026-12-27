#include <quick_fixes.h>
#include <code_analysis/binding/operators.h>

#include <algorithm>
#include <limits>

namespace jvav {
    using namespace mamba;

    namespace {
        using deduction = binding_diagnostic::template_deduction;

        bool source_type(type_symbol type) {
            return type != type_symbol::error && type != type_symbol::void_type && type != type_symbol::null_pointer &&
                type != type_symbol::reflection && type != type_symbol::register_value && type != type_symbol::machine_operand;
        }

        bool source_argument(const template_argument& argument) {
            if (!argument.record_template.empty()) return true;
            if (!source_type(argument.type)) return false;
            if (!std::holds_alternative<std::monostate>(argument.value) &&
                (argument.type == type_symbol::char8 || argument.type == type_symbol::char16 || argument.type == type_symbol::char32)) return false;
            if (const auto* address = std::get_if<static_address>(&argument.value)) return !address->file;
            return !std::holds_alternative<constant_array>(argument.value) &&
                (!std::holds_alternative<constant_string>(argument.value) || argument.type == type_symbol::string);
        }

        struct constant_options {
            std::size_t position;
            std::string_view name;
            std::vector<std::string> values{};
        };

        // Try the boundaries written in a single-parameter predicate, using
        // Mamba's integer and Boolean folding rules. Calls, queries and other
        // substitutions need a bound instance and cannot be guessed here.
        std::optional<constant_options> constrained_constants(const function_declaration& fn, std::string_view source) {
            if (!fn.constraint || fn.constraint->nodes.empty() || !fn.constraint->requirements.empty() ||
                fn.constraint->nodes.size() > 64 || fn.patterns.empty()) return {};
            const auto& nodes = fn.constraint->nodes;
            const auto first = std::ranges::find_if(nodes, [](const auto& node) { return std::holds_alternative<name_expression>(node.value); });
            if (first == nodes.end()) return {};
            const auto name = first->span.text(source);
            auto patterns = std::span(fn.patterns);
            if (fn.owner.length && !fn.is_static && !fn.extension && fn.constructor == constructor_kind::none)
                while (!patterns.empty() && patterns.front().spelling.offset < fn.name.offset) patterns = patterns.subspan(1);
            const auto param = std::ranges::find_if(patterns, [&](const auto& p) { return p.spelling.text(source) == name; });
            if (param == patterns.end() || param->pack || !param->value_type || param->implicit) return {};
            const auto type = param->value_type->text(source);
            if (type != "int" && type != "int32" && type != "bool") return {};
            constant_options choices{std::size_t(param - patterns.begin()), name};
            std::vector<std::int32_t> candidates;
            for (const auto& node : nodes) {
                if (node.query || node.move_prefix || node.ref_prefix || node.unsafe_prefix) return {};
                if (std::holds_alternative<name_expression>(node.value) && node.span.text(source) != name) return {};
                const auto* literal = std::get_if<literal_expression>(&node.value);
                if (!literal) continue;
                if (const auto* number = std::get_if<std::uint64_t>(&literal->value)) {
                    if (*number > std::numeric_limits<std::int32_t>::max()) return {};
                    const auto value = static_cast<std::int32_t>(*number);
                    candidates.push_back(value);
                    if (value < std::numeric_limits<std::int32_t>::max()) candidates.push_back(value + 1);
                    candidates.push_back(value - 1);
                    if (value > 0) {
                        candidates.push_back(-value);
                        candidates.push_back(-value - 1);
                    }
                } else if (!std::holds_alternative<bool>(literal->value)) return {};
            }
            std::vector<constant_value> values(nodes.size());
            auto accepts = [&](constant_value argument) {
                std::size_t bytes = 0;
                for (std::size_t i = 0; i < nodes.size(); ++i) {
                    const auto& node = nodes[i].value;
                    auto& result = values[i];
                    if (std::holds_alternative<name_expression>(node)) result = argument;
                    else if (const auto* literal = std::get_if<literal_expression>(&node)) {
                        if (const auto* value = std::get_if<bool>(&literal->value)) result = *value;
                        else result = static_cast<std::int32_t>(std::get<std::uint64_t>(literal->value));
                    } else if (const auto* group = std::get_if<parenthesized_expression>(&node)) {
                        if (group->expression.index >= i) return false;
                        result = values[group->expression.index];
                    } else if (const auto* unary = std::get_if<unary_expression>(&node)) {
                        if (unary->operand.index >= i) return false;
                        const auto& operand = values[unary->operand.index];
                        const auto op = detail::bind_unary(unary->operation, std::holds_alternative<bool>(operand) ? type_symbol::boolean : type_symbol::integer);
                        if (!op) return false;
                        result = detail::fold_unary(*op, operand);
                    } else if (const auto* binary = std::get_if<binary_expression>(&node)) {
                        if (binary->left.index >= i || binary->right.index >= i) return false;
                        result = detail::fold_binary(binary->operation, values[binary->left.index], values[binary->right.index], bytes);
                    } else return false;
                    if (std::holds_alternative<std::monostate>(result)) return false;
                }
                const auto* success = std::get_if<bool>(&values.back());
                return success && *success;
            };
            if (type == "bool") {
                if (accepts(true)) choices.values.emplace_back("true");
                if (accepts(false)) choices.values.emplace_back("false");
            } else {
                candidates.insert(candidates.end(), {1, 0, 2, -1, 4, 8, 16, 32, 64});
                std::set<std::int32_t> tried;
                for (auto value : candidates) {
                    if (tried.insert(value).second && accepts(value)) choices.values.push_back(std::to_string(value));
                    if (choices.values.size() == 4) break;
                }
            }
            if (choices.values.empty()) return {};
            return choices;
        }
    }

    std::vector<std::string> analysis::quick_fixes::reconcile_types(const diagnostic_site& site, const call_expression& call, const deduction& problem) {
        const bool widths = problem.reason == deduction::width_conflict;
        const auto& types = project.context.declarations;
        std::vector<type_symbol> targets;
        unsigned signed_bits = 0, unsigned_bits = 0;
        bool integers = true;
        std::vector<source_span> spans;
        for (auto id : problem.inputs) {
            if (id.index >= tree.root.index || !std::ranges::contains(call.arguments, id.index, &node_id::index)) return {};
            const auto span = tree[id].span;
            if (!span.length || span.offset < end_of(call.name) || end_of(span) > text.size() ||
                std::ranges::any_of(spans, [&](source_span other) { return span.offset < end_of(other) && end_of(span) > other.offset; })) return {};
            spans.push_back(span);
            const auto* value = unit.expression_for(id);
            if (!value || value->scalar || !source_type(value->type)) return {};
            const auto type = value->type;
            if (is_integer(type)) {
                auto& bits = is_unsigned_integer(type) ? unsigned_bits : signed_bits;
                bits = std::max(bits, integer_width(type));
            } else if (widths) return {};
            else integers = false;
            const auto target = widths ? integer_type(integer_width(type)) : type;
            if (!std::ranges::contains(targets, target)) targets.push_back(target);
        }
        if (targets.size() < 2) return {};
        // Signed and unsigned of the same width often have no implicit
        // conversion to each other. Offer a common wider type as well.
        if (!widths && integers && signed_bits && unsigned_bits >= signed_bits) {
            unsigned bits = 8;
            while (bits <= unsigned_bits && bits < max_integer_width) bits *= 2;
            if (bits > unsigned_bits) targets.push_back(integer_type(bits));
        }
        std::vector<std::string> arguments;
        for (auto target : targets) {
            const auto spelling = widths ? std::to_string(integer_width(target)) : visible_type(types.spelling(target));
            if (spelling.empty() || spelling.contains('$')) continue;
            bool implicit = true, numeric = true;
            json::array casts;
            std::string changed;
            for (auto id : problem.inputs) {
                const auto& input = tree[id];
                const auto& value = *unit.expression_for(id);
                const auto to = widths ? integer_type(integer_width(target), is_unsigned_integer(value.type)) : target;
                if (value.type == to) continue;
                implicit &= detail::conversion_to(value.type, to).has_value();
                if (!(is_integer(to) || is_floating(to)) || !(is_integer(value.type) || is_floating(value.type)) ||
                    input.ref_prefix || input.move_prefix || input.unsafe_prefix || !input.span.length || end_of(input.span) > text.size() ||
                    has_comment(input.span) || (is_integer(value.type) && is_integer(to) &&
                    !std::holds_alternative<std::monostate>(value.constant) && std::holds_alternative<std::monostate>(resize_integer(value.constant, to)))) {
                    numeric = false;
                    continue;
                }
                auto operand = std::string(input.span.text(text));
                if (operand.contains('\n')) {
                    numeric = false;
                    continue;
                }
                changed = operand;
                if (std::holds_alternative<binary_expression>(input.value) || std::holds_alternative<assignment_expression>(input.value))
                    operand = "(" + operand + ")";
                casts.push_back(edit({input.span, "(" + operand + " as " + types.spelling(to) + ")", {}}));
            }
            if (implicit) arguments.push_back(spelling);
            if (!numeric || casts.empty()) continue;
            const auto label = casts.size() == 1 && changed.size() <= 36 ? "'" + changed + "'" :
                std::to_string(casts.size()) + (chinese ? " 个实参" : " arguments");
            const auto title = (chinese ? "显式转换 " : "Convert ") + label +
                (widths ? (chinese ? " 到位宽 " : " to bit width ") : (chinese ? " 为 " : " explicitly to ")) + spelling;
            action(site, title, workspace(std::move(casts)), false);
        }
        return arguments;
    }

    std::vector<std::string> analysis::quick_fixes::template_choices(const call_expression& call, const deduction& problem, std::span<const template_source> candidates) const {
        const auto& types = project.context.declarations;
        const auto type = problem.constant_type;
        const bool constant = problem.reason == deduction::missing_constant || problem.reason == deduction::expected_constant;
        const bool record = problem.reason == deduction::record;
        const auto slot = problem.position;
        std::vector<std::string> choices;
        auto add = [&](std::string value) {
            if (choices.size() == 6 || value.empty() || value.contains('$') || value.contains("<error>") || value.contains('\n') || value.size() > 120 ||
                std::ranges::contains(choices, value)) return;
            choices.push_back(std::move(value));
        };
        auto add_type = [&](type_symbol value) {
            if (source_type(value)) add(visible_type(types.spelling(value)));
        };
        if (problem.reason == deduction::receiver) {
            add_type(type);
            return choices;
        }
        if (problem.reason == deduction::expected_type && slot < call.template_arguments.size()) {
            const auto argument = call.template_arguments[slot];
            if (const auto* bound = unit.expression_for(argument); bound && !bound->scalar) add_type(bound->type);
            const auto word = tree[argument].span.text(text);
            for (const auto& [path, candidate] : types.types)
                if (one_edit(word, short_name(path)) && source_type(candidate)) add(visible_type(path));
        }

        // Reuse concrete arguments from the same declaration. Never instantiate
        // new bodies just to populate a code action menu.
        if (candidates.size() == 1 && candidates.front().file_index < project.context.files.size()) {
            const auto primary = candidates.front();
            const auto& owner = project.context.files[primary.file_index];
            std::set<std::string> known;
            for (const auto& entry : owner.function_arguments) {
                const auto i = entry.first;
                const symbol_id instance{primary.file_index, i};
                if (project.context.function_source(instance) != primary) continue;
                const auto arguments = project.call_template_arguments(instance);
                if (slot >= arguments.size()) continue;
                const auto& value = arguments[slot];
                if (constant == std::holds_alternative<std::monostate>(value.value) ||
                    record != !value.record_template.empty() || !source_argument(value)) continue;
                if (problem.reason == deduction::null_argument && !detail::conversion_to(type_symbol::null_pointer, value.type)) continue;
                if (record) known.insert(value.record_template);
                else {
                    const auto printed = project.instance_name("", arguments.subspan(slot, 1));
                    known.insert(printed.substr(1, printed.size() - 2));
                }
            }
            for (const auto& value : known) add(value);
        }
        if (record) {
            for (const auto& [path, origin] : project.record_templates) {
                if (choices.size() == 6) break;
                const auto* declaration = std::get_if<native_type_declaration>(&project.definition(origin).value);
                if (!declaration || declaration->patterns.empty()) continue;
                const auto patterns = std::span(declaration->patterns);
                const auto arity = problem.record_arity;
                const auto fixed = patterns.size() - patterns.back().pack;
                if (arity > patterns.size() && fixed == patterns.size()) continue;
                if (std::ranges::any_of(patterns.first(std::min(arity, patterns.size())), [](const auto& p) { return p.value_type.has_value(); })) continue;
                if (arity < fixed && std::ranges::any_of(patterns.subspan(arity, fixed - arity), [](const auto& p) { return !p.default_type; })) continue;
                bool ambiguous = false;
                const auto found = unit.scope.lookup(project.record_templates, short_name(path), ambiguous);
                if (!ambiguous && found != project.record_templates.end() && found->first == path) add(std::string(short_name(path)));
            }
            return choices;
        }
        const auto visible = project.bindings_at(index, call.name.offset);
        if (problem.reason == deduction::null_argument) {
            auto nullable = [&](type_symbol type) {
                if (!source_type(type)) return;
                const auto target = detail::conversion_to(type_symbol::null_pointer, type) ? type : optional_of(type);
                if (target == type_symbol::error) return;
                if (std::ranges::all_of(problem.inputs, [&](node_id input) {
                    const auto* value = unit.expression_for(input);
                    return value && !value->scalar && detail::conversion_to(value->type, target).has_value();
                })) add_type(target);
            };
            for (auto input : problem.inputs) if (const auto* value = unit.expression_for(input)) nullable(value->type);
            for (const auto& [name, id] : visible.names) {
                if (choices.size() >= 4) break;
                nullable(project.binding_type(id));
            }
            nullable(type_symbol::integer);
            nullable(type_symbol::string);
            nullable(type_symbol::boolean);
        } else if (constant) {
            const bool inferred = type == type_symbol::void_type;
            for (const auto& [name, id] : visible.names) {
                const auto& symbol = project.context[id];
                if (name == "_" || name.find_first_not_of(identifier_characters) != text.npos ||
                    (!inferred && project.binding_type(id) != type)) continue;
                const auto* local = std::get_if<variable_symbol>(&symbol.value);
                const auto* parameter = std::get_if<parameter_symbol>(&symbol.value);
                if (parameter && parameter->requires_constant) add(name);
                if (!local) continue;
                const auto& owner = project.context.files[id.file_index].syntax.tree;
                if (local->declaration.index >= owner.nodes.size()) continue;
                const auto* decl = std::get_if<variable_declaration>(&owner[local->declaration].value);
                if (decl && decl->requires_constant) add(name);
            }
            if (is_enum_type(type)) {
                const auto& enumeration = types.definition(type);
                for (const auto& member : enumeration.members) add(visible_type(enumeration.name) + "." + member);
            } else if (is_integer(type) || inferred) {
                add("1");
                add("0");
                add("2");
            } else if (is_pointer(type)) add("null");
            else if (is_floating(type)) {
                add(type == type_symbol::single ? "1.0f" : "1.0");
                add(type == type_symbol::single ? "0.0f" : "0.0");
            } else if (type == type_symbol::string) add("\"\"");
            if (type == type_symbol::boolean || inferred) {
                add("true");
                add("false");
            }
        } else {
            for (auto input : call.arguments) {
                if (const auto* value = unit.expression_for(input); value && !value->scalar) add_type(value->type);
            }
            for (const auto& [name, id] : visible.names) {
                if (choices.size() >= 4) break;
                if (!project.context[id].scalar) add_type(project.binding_type(id));
            }
            add("int");
            add("string");
            add("bool");
            add("double");
        }
        return choices;
    }

    void analysis::quick_fixes::constrained_instances(const diagnostic_site& site, const call_expression& call, std::span<const template_source> candidates) {
        if (!call.labels.empty() || call.defaults_used || candidates.empty()) return;
        const auto& written = call.template_arguments;
        std::set<std::size_t> owners;
        for (const auto& candidate : candidates) owners.insert(candidate.file_index);
        std::map<std::string, json::array> options;
        for (auto file : owners) {
            if (file >= project.context.files.size()) continue;
            const auto& source = project.context.files[file];
            for (const auto& entry : source.function_arguments) {
                const symbol_id instance{file, entry.first};
                if (!std::ranges::contains(candidates, project.context.function_source(instance))) continue;
                const auto& fn = std::get<function_symbol>(project.context[instance].value);
                if (fn.parameters.size() != call.arguments.size() || fn.variadic) continue;
                const auto args = project.call_template_arguments(instance);
                if (args.empty() || args.size() < written.size() || !std::ranges::all_of(args, source_argument) ||
                    std::ranges::any_of(args, [](const auto& arg) { return !arg.record_template.empty(); })) continue;
                bool matches = true;
                for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                    const auto input = call.arguments[i];
                    const auto* value = unit.expression_for(input);
                    const auto& param = std::get<parameter_symbol>(project.context[fn.parameters[i]].value);
                    if (!value || value->scalar != project.context[fn.parameters[i]].scalar || tree[input].ref_prefix != param.reference ||
                        (param.borrow != borrow_kind::none && value->type != param.type) || !detail::conversion_to(value->type, param.type)) {
                        matches = false;
                        break;
                    }
                }
                if (!matches) continue;
                const auto list = project.instance_name("", args);
                if (list.contains('$') || list.contains("<error>") || list.size() > 120 || options.contains(list)) continue;
                json::array edits;
                for (std::size_t i = 0; i < written.size(); ++i) {
                    const auto span = tree[written[i]].span;
                    const auto arg = project.instance_name("", args.subspan(i, 1));
                    const auto value = arg.substr(1, arg.size() - 2);
                    if (span.text(text) == value) continue;
                    if (has_comment(span)) {
                        matches = false;
                        break;
                    }
                    edits.push_back(edit({span, value, {}}));
                }
                if (!matches) continue;
                if (args.size() > written.size()) {
                    const auto suffix = project.instance_name("", args.subspan(written.size()));
                    const auto at = written.empty() ? end_of(call.name) : end_of(tree[written.back()].span);
                    edits.push_back(edit({{at, 0}, written.empty() ? suffix : ", " + suffix.substr(1, suffix.size() - 2), {}}));
                }
                if (!edits.empty()) options.emplace(list, std::move(edits));
            }
        }
        unsigned count = 0;
        for (auto& [list, edits] : options) {
            const auto title = (chinese ? "改用已有实例的模板实参 " : "Use previously instantiated template arguments ") + list;
            action(site, title, workspace(std::move(edits)), false);
            if (++count == 5) break;
        }
    }

    void analysis::quick_fixes::deduction_fixes(const diagnostic_site& site, const deduction& problem, std::span<const template_source> candidates) {
        const auto callee = problem.callee;
        const auto after = end_of(callee);
        if (!callee.length || after >= text.size() || !identifier_characters.contains(text[after - 1])) return;
        const auto found = std::ranges::find_if(tree.nodes, [&](const syntax_node& node) {
            const auto* call = std::get_if<call_expression>(&node.value);
            return call && call->name.offset == callee.offset && call->name.length == callee.length &&
                !call->iteration_call && !call->invoke_value && call->protocol_member.empty() &&
                node.span.offset <= site.span.offset && end_of(node.span) >= end_of(site.span);
        });
        if (found == tree.nodes.end() || end_of(found->span) > text.size()) return;
        const auto& call = std::get<call_expression>(found->value);
        const auto& written = call.template_arguments;
        const auto slot = problem.position;
        const auto next = text.find_first_not_of(" \t\r\n", after);
        if (next >= end_of(found->span)) return;
        if (written.empty()) {
            if (text[next] != '(' && !(call.trailing_lambda && text[next] == '{')) return;
        } else {
            if (text[after] != '<') return;
            auto previous = after;
            for (auto id : written) {
                if (id.index >= tree.root.index) return;
                const auto span = tree[id].span;
                if (span.offset <= previous || !span.length || end_of(span) >= end_of(found->span)) return;
                previous = end_of(span);
            }
        }
        auto remove_tail = [&](std::size_t keep, std::string_view title) {
            if (keep >= written.size()) return;
            const auto last = end_of(tree[written.back()].span);
            auto start = after, end = last;
            if (keep) {
                start = text.find_first_not_of(" \t\r\n", end_of(tree[written[keep - 1]].span));
                if (start >= tree[written[keep]].span.offset || text[start] != ',') return;
            } else {
                const auto close = text.find_first_not_of(" \t\r\n", last);
                if (close >= end_of(found->span) || text[close] != '>') return;
                end = close + 1;
            }
            const source_span tail{start, end - start};
            if (!has_comment(tail)) offer(site, {tail, {}, title}, false);
        };
        if (problem.reason == deduction::excess) {
            remove_tail(slot, chinese ? "移除多余的模板实参" : "Remove excess template arguments");
            if (slot && !call.arguments.empty())
                remove_tail(0, chinese ? "移除全部显式模板实参，重新推导" : "Remove all explicit template arguments and deduce again");
            return;
        }
        std::optional<constant_options> constrained;
        if (candidates.size() == 1 && (problem.reason == deduction::constraint_failure ||
            problem.reason == deduction::missing_constant || problem.reason == deduction::expected_constant)) {
            const auto candidate = candidates.front();
            if (candidate.file_index < project.files.size() &&
                candidate.node_index < project.context.files[candidate.file_index].syntax.tree.nodes.size()) {
                const auto* fn = std::get_if<function_declaration>(&project.definition(candidate).value);
                if (fn) constrained = constrained_constants(*fn, *project.files[candidate.file_index].text);
            }
        }
        if (problem.reason == deduction::constraint_failure) {
            if (constrained && constrained->position <= written.size()) {
                const bool insert = constrained->position == written.size();
                const auto at = written.empty() ? after : end_of(tree[written.back()].span);
                const auto span = insert ? source_span{at, 0} : tree[written[constrained->position]].span;
                if (!has_comment(span)) {
                    for (const auto& value : constrained->values) {
                        if (span.text(text) == value) continue;
                        const auto change = !insert ? value : written.empty() ? "<" + value + ">" : ", " + value;
                        const auto title = (chinese ? "按 where 条件设置 " : "Set template argument ") +
                            std::string(constrained->name) + " = " + value;
                        offer(site, {span, change, title}, false);
                    }
                }
            }
            constrained_instances(site, call, candidates);
            if (!written.empty() && !call.arguments.empty())
                remove_tail(0, chinese ? "移除显式模板实参，按调用实参重新推导" : "Deduce template arguments from the call instead");
            return;
        }
        const bool conflict = problem.reason == deduction::type_conflict || problem.reason == deduction::width_conflict;
        const auto choices = conflict ? reconcile_types(site, call, problem) :
            constrained && constrained->position == slot ? std::move(constrained->values) : template_choices(call, problem, candidates);
        if (slot < written.size()) {
            const auto target = tree[written[slot]].span;
            if (target.offset != site.span.offset || target.length != site.span.length || has_comment(target)) return;
            for (const auto& choice : choices) {
                if (choice == target.text(text)) continue;
                const auto title = (chinese ? "将模板实参改为 " : "Change template argument to ") + choice;
                offer(site, {target, choice, title}, false);
            }
            if (slot + 1 == written.size() && !call.arguments.empty() && problem.reason != deduction::record)
                remove_tail(slot, chinese ? "移除该实参，让编译器重新推导" : "Remove this template argument and deduce it");
            return;
        }
        if (written.size() + problem.prefix.size() != slot || !std::ranges::all_of(problem.prefix, source_argument)) return;
        std::string prefix;
        for (const auto& arg : problem.prefix) {
            if (!arg.record_template.empty()) prefix += arg.record_template;
            else {
                const auto value = project.instance_name("", std::span(&arg, 1));
                prefix += value.substr(1, value.size() - 2);
            }
            prefix += ", ";
        }
        if (prefix.contains('$') || prefix.contains("<error>")) return;
        const auto insert = written.empty() ? after : end_of(tree[written.back()].span);
        for (const auto& choice : choices) {
            const auto argument = prefix + choice;
            const auto change = written.empty() ? "<" + argument + ">" : ", " + argument;
            const auto title = conflict ? (chinese ? "显式指定模板实参以解决推导冲突 " : "Resolve conflicting deductions with ") +
                (written.empty() ? change : argument) : (chinese ? "补充模板实参 " : "Supply template argument ") + argument;
            offer(site, {{insert, 0}, change, title}, false);
        }
    }
} // namespace jvav
