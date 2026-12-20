#include <analysis.h>

#include <algorithm>
#include <charconv>
#include <iterator>

namespace jvav {
    using namespace mamba;

    namespace {
        std::size_t end_of(source_span span) { return span.offset + span.length; }

        bool contains(source_span span, std::size_t byte) {
            return span.offset <= byte && byte <= end_of(span);
        }

        // The compiler keeps type annotations as source spans. Use the same
        // lexer for their components and for unfinished argument lists.
        struct part {
            token_kind kind;
            source_span span;
        };

        std::vector<part> parts(std::string_view text, source_span range) {
            std::vector<part> result;
            std::visit([&](const auto& columns) {
                for (std::size_t i = 0; i < columns.kinds.size(); ++i) {
                    const auto offset = range.offset + columns.starts[i];
                    auto kind = columns.kinds[i];
                    if (kind == token_kind::shift_right) {
                        result.push_back({ token_kind::greater, { offset, 1 } });
                        result.push_back({ token_kind::greater, { offset + 1, 1 } });
                    } else {
                        result.push_back({ kind, { offset, columns.lengths[i] } });
                    }
                }
            }, lex({ range.offset, range.text(text) }));
            return result;
        }

        std::span<const template_pattern> patterns(const syntax_node& node) {
            if (const auto* fn = std::get_if<function_declaration>(&node.value)) return fn->patterns;
            if (const auto* record = std::get_if<native_type_declaration>(&node.value)) return record->patterns;
            return {};
        }

        std::string pattern_label(const template_pattern& pattern, std::string_view text) {
            auto result = std::string(pattern.spelling.text(text));
            if (pattern.value_type) result += ": " + std::string(pattern.value_type->text(text));
            if (pattern.pack) result += "...";
            return result;
        }

        std::string_view trim(std::string_view text) {
            text.remove_prefix(std::min(text.size(), text.find_first_not_of(" \t\r\n")));
            return text.substr(0, text.find_last_not_of(" \t\r\n") + 1);
        }
    }

    const syntax_node& analysis::definition(template_source source) const {
        return context.files.at(source.file_index).syntax.tree.nodes.at(source.node_index);
    }

    bool analysis::abbreviated_template(template_source source) const {
        const auto* fn = std::get_if<function_declaration>(&definition(source).value);
        return fn && !fn->patterns.empty() && std::ranges::all_of(fn->patterns, &template_pattern::implicit);
    }

    std::string analysis::template_header(template_source source) const {
        const auto& node = definition(source);
        const std::string_view text = *files[source.file_index].text;
        if (const auto* fn = std::get_if<function_declaration>(&node.value)) {
            if (!fn->body()) return std::string(node.span.text(text));
            const auto end = context.files[source.file_index].syntax.tree[*fn->body()].span.offset;
            return std::string(trim(text.substr(node.span.offset, end - node.span.offset)));
        }
        const auto& record = std::get<native_type_declaration>(node.value);
        std::string result = record.is_class ? "class " : record.is_union ? "union " : "struct ";
        result += record.name.text(text);
        for (std::size_t i = 0; i < record.patterns.size(); ++i) {
            result += i ? ", " : "<";
            result += pattern_label(record.patterns[i], text);
        }
        if (!record.patterns.empty()) result += ">";
        return result;
    }

    std::optional<template_source> analysis::template_origin(const name_target& target) const {
        if (const auto* decl = std::get_if<template_source>(&target)) return *decl;
        if (const auto* id = std::get_if<symbol_id>(&target)) {
            const auto* fn = std::get_if<function_symbol>(&context[*id].value);
            if (!fn) return {};
            const auto& syntax = context.function_syntax(*id);
            if (!syntax.template_origin && syntax.patterns.empty()) return {};
            return template_source{ id->file_index, syntax.template_origin.value_or(fn->declaration).index };
        }
        if (const auto* type = std::get_if<type_symbol>(&target); type && is_native_type(*type)) {
            const auto& entry = context.declarations.native_definition(*type);
            if (context.files[entry.file_index].template_definitions.contains(entry.node_index))
                return template_source{ entry.file_index, entry.node_index };
        }
        return {};
    }

    bool analysis::references(const occurrence& hit, const occurrence& query) const {
        if (hit.refers_to(query)) return true;
        for (const auto& selection : hit.selections) {
            if (references({ hit.span, selection, false }, query)) return true;
        }
        for (const auto& selection : query.selections) {
            if (references(hit, { query.span, selection, false })) return true;
        }
        if (const auto* field = std::get_if<field_name>(&query.target)) {
            const auto* other = std::get_if<field_name>(&hit.target);
            return other && field->owner == other->owner && field->ordinal == other->ordinal;
        }
        const auto requested = template_origin(query.target);
        if (!requested) return false;
        const auto selected = template_origin(hit.target);
        if (!selected) return false;
        // A primary covers the entire family. A specialization covers only
        // those instances that selected its own source definition.
        if (*selected == *requested) return true;
        const auto& defs = context.files[selected->file_index].template_definitions;
        const auto it = defs.find(selected->node_index);
        return it != defs.end() && it->second.primary == *requested;
    }

    std::optional<template_source> analysis::lookup_template(std::size_t index, std::string_view name) const {
        bool ambiguous = false;
        const auto& scope = context.files[index].scope;
        const auto fn = context.lookup_call(scope, name, ambiguous);
        if (fn != context.functions.end()) {
            for (const auto id : context.function_overloads(fn->second))
                if (auto origin = template_origin(id)) return origin;
            return template_origin(fn->second);
        }
        if (ambiguous) return {};
        const auto record = scope.lookup(record_templates, name, ambiguous);
        if (record != record_templates.end()) return record->second;
        return {};
    }

    void analysis::index_type_names(std::size_t index, source_span span) {
        using enum token_kind;
        auto& file = files[index];
        const auto& unit = context.files[index];
        const auto& declarations = context.declarations;
        const std::string_view text = *file.text;
        const auto tokens = parts(text, span);
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i].kind == number || tokens[i].kind == wide_number || tokens[i].kind == floating_number) {
                file.numbers.push_back(tokens[i].span);
                continue;
            }
            if (tokens[i].kind != identifier) continue;
            if (i + 2 < tokens.size() && tokens[i + 1].kind == colon) {
                // A name in a function type documents a parameter without binding a variable.
                const auto start = tokens[i + 2].span.offset;
                for (const auto& fn : unit.syntax.tree.function_types) {
                    if (start < fn.span.offset || start >= end_of(fn.span)) continue;
                    const auto found = std::ranges::find(fn.parameters, start, &source_span::offset);
                    if (found == fn.parameters.end()) continue;
                    file.names.push_back({ tokens[i].span, contract_parameter{ std::string(found->text(text)), start }, true });
                    break;
                }
                continue;
            }
            const auto start = tokens[i].span.offset;
            while (i + 2 < tokens.size() && tokens[i + 1].kind == dot && tokens[i + 2].kind == identifier) i += 2;
            const auto id = tokens[i].span;
            const auto path = path_name(text.substr(start, end_of(id) - start));
            bool ambiguous = false;
            if (i + 1 < tokens.size() && tokens[i + 1].kind == less) {
                auto end = end_of(id);
                unsigned depth = 0;
                for (auto j = i + 1; j < tokens.size(); ++j) {
                    if (tokens[j].kind == less) ++depth;
                    if (tokens[j].kind == greater && --depth == 0) {
                        end = end_of(tokens[j].span);
                        break;
                    }
                }
                const auto spelling = path_name(text.substr(start, end - start));
                if (const auto it = unit.record_annotations.find(spelling); it != unit.record_annotations.end())
                    file.names.push_back({ id, it->second, false });
                else if (auto record = unit.scope.lookup(record_templates, path, ambiguous); record != record_templates.end())
                    file.names.push_back({ id, record->second, false });
                continue;
            }
            if (const auto scalar = declarations.named_type(unit.scope, path)) {
                file.names.push_back({ id, scalar_name{ *scalar }, false });
                continue;
            }
            auto type = declarations.resolve(unit.scope, path, ambiguous);
            if ((path == "bitint" || path == "ubitint") && i + 3 < tokens.size() && tokens[i + 1].kind == open_parenthesis)
                type = lookup_type(path_name(text.substr(start, end_of(tokens[i + 3].span) - start)));
            if (type != type_symbol::error) {
                file.names.push_back({ id, type, false });
                continue;
            }
            if (!path.contains('.') || i < 2) continue;
            type = declarations.resolve(unit.scope, path.substr(0, path.rfind('.')), ambiguous);
            if (!is_enum_type(type)) continue;
            file.names.push_back({ tokens[i - 2].span, type, false });
            const auto& members = declarations.definition(type).members;
            const auto member = std::ranges::find(members, id.text(text));
            if (member != members.end())
                file.names.push_back({ id, enum_member{ type, static_cast<std::size_t>(member - members.begin()) }, false });
        }
    }

    void analysis::index_templates(std::size_t index) {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        auto& file = files[index];
        const std::string_view text = *file.text;
        auto declare = [&](template_binding binding) {
            if (!binding.name.length) return;
            const auto name = binding.name;
            file.locals.emplace(name.offset, std::move(binding));
            file.names.push_back({ name, binding_name{ index, name.offset }, true });
        };

        for (const auto& decl : tree.concepts) {
            if (!decl.name.length || !decl.condition) continue;
            const source_span scope{ decl.name.offset, end_of(decl.condition->span) - decl.name.offset };
            declare({ decl.name, scope, binding_kind::concept_name, "concept " + std::string(scope.text(text)) });
            std::map<std::string_view, source_span> parameters;
            for (const auto& pattern : decl.patterns) {
                const auto name = pattern.spelling;
                parameters.emplace(name.text(text), name);
                declare({ name, scope, binding_kind::type, std::string(name.text(text)) });
            }
            for (const auto& param : decl.parameters) {
                parameters.emplace(param.name.text(text), param.name);
                declare({ param.name, scope, binding_kind::value,
                    std::string(param.name.text(text)) + ": " + std::string(param.type.text(text)) });
            }
            for (const auto& part : parts(text, scope)) {
                if (part.kind != token_kind::identifier) continue;
                const auto it = parameters.find(part.span.text(text));
                if (it != parameters.end() && it->second.offset < part.span.offset)
                    file.names.push_back({ part.span, binding_name{ index, it->second.offset }, false });
            }
        }
        // Concept applications are also visible in detached requirements and
        // incomplete declarations with no instantiated function body.
        if (!concept_names.empty() && text.contains('<')) {
            const auto tokens = parts(text, { 0, text.size() });
            for (std::size_t i = 0; i + 1 < tokens.size(); ++i) {
                const auto& token = tokens[i];
                if (token.kind != token_kind::identifier || tokens[i + 1].kind != token_kind::less) continue;
                auto first = i;
                while (first >= 2 && tokens[first - 1].kind == token_kind::dot &&
                       tokens[first - 2].kind == token_kind::identifier) first -= 2;
                const source_span path{ tokens[first].span.offset, end_of(token.span) - tokens[first].span.offset };
                bool ambiguous = false;
                const auto it = unit.scope.lookup(concept_names, path_name(path.text(text)), ambiguous);
                if (!ambiguous && it != concept_names.end() && it->second != binding_name{ index, token.span.offset })
                    file.names.push_back({ token.span, it->second, false });
            }
        }

        // Keep source scopes available even when nobody instantiates this
        // template. Copies of a loop body must not duplicate its occurrences.
        std::size_t first = 0;
        for (auto root : std::get<compilation_unit>(tree[tree.root].value).members) {
            if (root.index >= tree.root.index) break;
            const auto begin = first;
            first = root.index + 1;
            const auto& node = tree[root];
            const auto list = patterns(node);
            if (list.empty()) continue;
            const auto info = unit.template_definitions.find(root.index);
            const auto introduced = info == unit.template_definitions.end() ? std::span<const source_span>{}
                : std::span<const source_span>(info->second.parameters);
            const auto* fn = std::get_if<function_declaration>(&node.value);
            const auto name = fn ? fn->name : std::get<native_type_declaration>(node.value).name;
            for (const auto& pattern : list) {
                const auto span = pattern.spelling;
                const auto parameter = std::ranges::find(introduced, span.offset, &source_span::offset);
                if (parameter != introduced.end()) {
                    const auto id = *parameter;
                    const auto kind = pattern.value_type && !pattern.value_type->text(text).contains('<')
                        ? binding_kind::value : binding_kind::type;
                    auto detail = pattern.value_type ? pattern_label(pattern, text) : std::string(id.text(text)) + (pattern.pack ? "..." : "");
                    declare({ id, node.span, kind, std::move(detail), pattern.pack });
                } else if (span.length) {
                    index_type_names(index, span);
                }
                if (pattern.value_type) index_type_names(index, *pattern.value_type);
            }

            std::map<std::string_view, symbol_id> params;
            if (fn && unit.symbol_for(root)) {
                const auto& signature = std::get<function_symbol>(context[*unit.symbol_for(root)].value);
                for (const auto id : signature.parameters) params.emplace(context[id].name, id);
            }
            std::vector<source_span> scopes{ node.span };
            for (auto j = root.index; j > begin;) {
                const auto& syntax = tree.nodes[--j];
                while (scopes.size() > 1 && syntax.span.offset < scopes.back().offset) scopes.pop_back();
                if (std::holds_alternative<block_statement>(syntax.value) || std::holds_alternative<for_statement>(syntax.value)) {
                    scopes.push_back(syntax.span);
                } else if (const auto* lambda = std::get_if<lambda_expression>(&syntax.value)) {
                    const auto& decl = std::get<function_declaration>(tree[lambda->declaration].value);
                    for (const auto& param : decl.parameters) {
                        auto detail = std::string(param.name.text(text));
                        if (param.type.length) detail += ": " + std::string(param.type.text(text));
                        declare({ param.name, syntax.span, binding_kind::closure_parameter, std::move(detail), false, false });
                    }
                } else if (const auto* loop = std::get_if<pack_iteration>(&syntax.value)) {
                    declare({ loop->element, tree[loop->body].span, binding_kind::pack_item,
                              std::string(loop->element.text(text)) + " in " + std::string(loop->pack.text(text)) });
                } else if (const auto* local = std::get_if<variable_declaration>(&syntax.value)) {
                    if (mamba::symbol::implicit_local_name(local->name.text(text))) continue;
                    const auto start = end_of(syntax.span);
                    const auto end = std::max(start, end_of(scopes.back()));
                    const bool immutable = local->keyword == token_kind::val_keyword;
                    auto detail = std::string(immutable ? "val " : "var ") + std::string(local->name.text(text));
                    if (local->type) detail += ": " + std::string(local->type->text(text));
                    declare({ local->name, { start, end - start }, binding_kind::local, std::move(detail), false, immutable });
                } else if (const auto* call = std::get_if<call_expression>(&syntax.value); call && call->instruction == instruction_kind::none) {
                    const auto path = path_name(call->name.text(text));
                    const auto short_id = short_name(path);
                    if (short_id.empty() || short_id.size() > call->name.length) continue;
                    const source_span id{ end_of(call->name) - short_id.size(), short_id.size() };
                    bool ambiguous = false;
                    const auto target = context.lookup_call(unit.scope, path, ambiguous);
                    if (target != context.functions.end() && context.function_overloads(target->second).empty())
                        file.names.push_back({ id, target->second, false });
                    else if (const auto record = unit.scope.lookup(record_templates, path, ambiguous); record != record_templates.end())
                        file.names.push_back({ id, record->second, false });
                }
            }

            // Resolve an annotated receiver even if the function has no instances.
            // Later, index_selections replaces these provisional field targets.
            auto index_field = [&](source_span receiver_type, source_span member) {
                if (!member.length) return;
                const auto path = path_name(receiver_type.text(text));
                bool ambiguous = false;
                const auto open = path.find('<');
                const auto base = unit.scope.lookup(record_templates, path.substr(0, open), ambiguous);
                if (open == path.npos || base == record_templates.end()) return;
                std::vector<name_target> fields;
                for (std::size_t i = 0; i < files.size(); ++i) {
                    for (const auto& [node_index, definition_info] : context.files[i].template_definitions) {
                        if (definition_info.primary != base->second) continue;
                        const template_source source{ i, node_index };
                        const auto& record = std::get<native_type_declaration>(definition(source).value);
                        if (!record.fields) continue;
                        for (std::size_t k = 0; k < record.fields->size(); ++k) {
                            if (record.fields->at(k).name.text(*files[i].text) == member.text(text))
                                fields.emplace_back(field_name{ source, k });
                        }
                    }
                }
                if (fields.empty()) return;
                occurrence use{ member, fields.front(), false };
                if (fields.size() > 1) use.selections = std::move(fields);
                file.names.push_back(std::move(use));
            };
            const auto tokens = parts(text, node.span);
            auto pack_length = [&](std::size_t j) {
                if (j + 2 >= tokens.size() || tokens[j + 1].kind != token_kind::dot ||
                    tokens[j + 2].span.text(text) != "length") return;
                static constexpr builtin_member length{ "length", "int", "The number of elements in this pack, known at instantiation." };
                file.names.push_back({ tokens[j + 2].span, member_access{ type_symbol::error, &length }, false });
            };
            for (std::size_t j = 0; j < tokens.size(); ++j) {
                const auto span = tokens[j].span;
                const bool receiver_type = fn && fn->extension && span.offset >= fn->owner.offset && span.offset < end_of(fn->owner);
                if (tokens[j].kind != token_kind::identifier || (!receiver_type && span.offset <= name.offset) ||
                    (j && tokens[j - 1].kind == token_kind::dot)) continue;
                const auto word = span.text(text);
                if (receiver_type) {
                    for (const auto id : introduced) {
                        if (id.text(text) == word) file.names.push_back({ span, binding_name{ index, id.offset }, false });
                    }
                    continue;
                }
                bool shadowed = false;
                for (auto it = file.locals.upper_bound(span.offset); it != file.locals.begin();) {
                    const auto& binding = (--it)->second;
                    if (binding.name.offset < node.span.offset) break;
                    if (binding.name.text(text) != word) continue;
                    if (binding.name.offset == span.offset) {
                        shadowed = true;
                        break;
                    }
                    if (!contains(binding.scope, span.offset)) continue;
                    file.names.push_back({ span, binding_name{ index, binding.name.offset }, false });
                    if (binding.pack) pack_length(j);
                    shadowed = true;
                    break;
                }
                if (shadowed) continue;
                if (auto it = params.find(word); it != params.end() && fn && fn->body() &&
                    (contains(tree[*fn->body()].span, span.offset) || std::ranges::any_of(fn->contracts.conditions,
                        [&](const auto& condition) { return contains(condition.span, span.offset); }))) {
                    file.names.push_back({ span, it->second, false });
                    if (!fn->parameters.empty() && fn->parameters.back().pack && fn->parameters.back().name.text(text) == word) {
                        pack_length(j);
                    } else if (j + 2 < tokens.size() && tokens[j + 1].kind == token_kind::dot &&
                               tokens[j + 2].kind == token_kind::identifier) {
                        for (const auto& param : fn->parameters)
                            if (param.name.text(text) == word || (!param.name.length && word == "this"))
                                index_field(param.type, tokens[j + 2].span);
                    }
                    continue;
                }
            }
        }
    }

    std::span<const symbol_id> analysis::label_parameters(symbol_id callee) const {
        // A specialization may have different local names. Calls use the
        // labels of the primary even when navigation selects a specialization.
        if (const auto primary = primary_of(callee)) {
            const auto& unit = context.files[primary->file_index];
            if (const auto id = unit.symbol_for({ primary->node_index })) callee = *id;
        }
        return std::get<function_symbol>(context[callee].value).parameters;
    }

    void analysis::index_selections(std::size_t index) {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        auto& file = files[index];
        file.parameter_types.clear();
        const std::string_view text = *file.text;
        for (const auto& [symbol, args] : unit.function_arguments) {
            const auto& fn = std::get<function_symbol>(unit.symbols.at(symbol).value);
            const auto& syntax = context.function_syntax({ index, symbol });
            if (!syntax.template_origin) continue;
            for (const auto id : fn.parameters) {
                const auto& item = context[id];
                const auto type = std::get<parameter_symbol>(item.value).type;
                if (type != type_symbol::error) file.parameter_types[item.name_span.offset].insert(type);
            }
            const auto& original = std::get<function_declaration>(tree[*syntax.template_origin].value);
            if (original.patterns.empty()) continue;
            const auto& info = unit.template_definitions.at(syntax.template_origin->index);
            for (std::size_t i = 0; i < args.size(); ++i) {
                const auto& pattern = original.patterns[std::min(i, original.patterns.size() - 1)];
                if (std::ranges::find(info.parameters, pattern.spelling.offset, &source_span::offset) == info.parameters.end()) continue;
                auto type = args[i].type;
                if (!pattern.value_type) {
                    for (char ch : pattern.spelling.text(text))
                        if (ch == '*' && is_pointer(type)) type = pointee(type);
                }
                file.parameter_types[pattern.spelling.offset].insert(type);
            }
        }
        std::map<std::size_t, occurrence> sites;
        auto add = [&](source_span span, name_target target) {
            if (!span.length) return;
            auto [it, inserted] = sites.try_emplace(span.offset, occurrence{ span, target, false });
            if (inserted || it->second.target == target) return;
            auto& alternatives = it->second.selections;
            if (alternatives.empty()) alternatives.push_back(it->second.target);
            if (!std::ranges::contains(alternatives, target)) alternatives.push_back(target);
        };
        for (auto j = tree.root.index + 1; j < tree.nodes.size(); ++j) {
            const auto& syntax = tree.nodes[j];
            const auto* bound = unit.expression_for({ j });
            if (!bound) continue;
            if (const auto closure = unit.closures.find(j); closure != unit.closures.end()) {
                const auto& decl = context.function_syntax(closure->second.function);
                const auto& fn = std::get<function_symbol>(context[closure->second.function].value);
                add(decl.name, closure_site{ j });
                for (std::size_t i = 0; i < std::min(decl.parameters.size(), fn.parameters.size()); ++i) {
                    const auto type = binding_type(fn.parameters[i]);
                    if (type != type_symbol::error) file.parameter_types[decl.parameters[i].name.offset].insert(type);
                }
                continue;
            }
            if (const auto address = unit.function_addresses.find(j); address != unit.function_addresses.end()) {
                const auto word = short_name(syntax.span.text(text));
                add({ end_of(syntax.span) - word.size(), word.size() }, address->second);
                continue;
            }
            if (const auto* call = std::get_if<call_expression>(&syntax.value)) {
                if (call->invoke_value) continue;
                const auto word = short_name(call->name.text(*file.text));
                const source_span span{ end_of(call->name) - word.size(), word.size() };
                if (const auto id = unit.symbol_for({ j })) {
                    if (call->method || template_origin(*id) || !context.function_overloads(*id).empty()) add(span, *id);
                    if (!call->labels.empty()) {
                        const auto params = label_parameters(*id);
                        call->for_each_bound_label([&](source_span label, std::size_t position) {
                            if (position < params.size()) add(label, params[position]);
                        });
                    }
                } else if (auto target = indirect_target(index, j, *call)) {
                    // All instantiations refer to one local declaration, even
                    // when each copy has a different concrete callback type.
                    if (const auto* id = std::get_if<symbol_id>(&*target); id && id->file_index == index) {
                        const auto offset = context[*id].name_span.offset;
                        if (file.locals.contains(offset)) {
                            const auto type = binding_type(*target);
                            if (is_function_pointer(type)) file.parameter_types[offset].insert(type);
                            *target = binding_name{ index, offset };
                        }
                    }
                    add(span, *target);
                    if (span.length) sites.at(span.offset).indirect_call = true;
                } else if (const auto it = unit.record_constructors.find(j); it != unit.record_constructors.end()) {
                    add(span, it->second);
                } else if (is_struct_type(bound->type) || is_class_type(bound->type)) add(span, bound->type);
                continue;
            }
            if (!bound->operation || bound->operation->operation != token_kind::dot) continue;
            const auto receiver = bound->operation->operand_type;
            const auto type = is_struct_pointer(receiver) ? pointee(receiver) : receiver;
            if (!is_struct_type(type) && !is_class_type(type)) continue;
            const auto& record = context.declarations.native_definition(type);
            const field_name field{ { record.file_index, record.node_index }, bound->operation->field_index, type };
            if (const auto* access = std::get_if<qualified_name_expression>(&syntax.value)) add(access->member, field);
            if (const auto* op = std::get_if<unary_expression>(&syntax.value)) add(op->operator_span, field);
        }
        for (auto& [offset, site] : sites) file.names.push_back(std::move(site));
    }

    json::object analysis::selected_location(const name_target& target) const {
        if (const auto* id = std::get_if<symbol_id>(&target)) return location(id->file_index, context[*id].name_span);
        if (const auto* field = std::get_if<field_name>(&target)) {
            const auto& record = std::get<native_type_declaration>(definition(field->owner).value);
            return location(field->owner.file_index, record.fields->at(field->ordinal).name);
        }
        const auto& entry = context.declarations.native_definition(std::get<type_symbol>(target));
        const auto& node = definition({ entry.file_index, entry.node_index });
        return location(entry.file_index, std::get<native_type_declaration>(node.value).name);
    }

    void analysis::suggest_parameters(json::array& result, std::size_t index, std::size_t byte, std::optional<bool> type_argument) const {
        const auto& file = files[index];
        std::set<std::string_view> seen;
        for (auto it = file.locals.rbegin(); it != file.locals.rend(); ++it) {
            const auto& binding = it->second;
            if (binding.kind == binding_kind::concept_name) continue;
            if (binding.name.offset >= byte) continue;
            if (!contains(binding.scope, byte)) {
                const auto end = end_of(binding.scope);
                if (byte < end || !end || end > file.text->size() || (*file.text)[end - 1] == '}' ||
                    std::string_view(*file.text).substr(end, byte - end).find_first_not_of(" \t\r\n") != std::string_view::npos) continue;
            }
            const bool type = binding.kind == binding_kind::type;
            if (type_argument && (*type_argument != type || (!type && binding.kind != binding_kind::value))) continue;
            const auto word = binding.name.text(*file.text);
            if (!seen.insert(word).second) continue;
            result.push_back(json::object{ { "label", word }, { "kind", type ? 25 : binding.read_only ? 21 : 6 },
                                           { "detail", binding.detail } });
            if (binding.pack) result.push_back(json::object{ { "label", std::string(word) + "..." }, { "kind", 6 }, { "detail", "Expand parameter pack" } });
        }
    }

    std::optional<json::array> analysis::suggest_fields(std::size_t index, std::string_view before_word) const {
        const auto dot = before_word.find_last_not_of(" \r\n\t");
        if (dot == before_word.npos || before_word[dot] != '.') return {};
        const auto last = before_word.substr(0, dot).find_last_not_of(" \r\n\t");
        if (last == before_word.npos) return {};
        const auto& file = files[index];
        const auto& unit = context.files[index];
        const auto* receiver = file.name_at(last);
        auto type = type_symbol::error;
        std::optional<std::size_t> scalar;
        bool pack = false;
        if (receiver) {
            if (auto* local = std::get_if<binding_name>(&receiver->target)) pack = file.locals.at(local->offset).pack;
            if (auto* field = std::get_if<field_name>(&receiver->target); field && field->receiver != type_symbol::error)
                type = context.declarations.native_definition(field->receiver).fields.at(field->ordinal).second;
            if (auto* id = std::get_if<symbol_id>(&receiver->target)) {
                const auto& symbol = context[*id];
                scalar = symbol.scalar;
                if (auto* var = std::get_if<variable_symbol>(&symbol.value)) type = var->type.value_or(type_symbol::error);
                if (auto* param = std::get_if<parameter_symbol>(&symbol.value)) {
                    type = param->type;
                    const auto& fn = context.function_syntax(param->function);
                    pack = !fn.parameters.empty() && fn.parameters.back().pack && fn.parameters.back().name.offset == symbol.name_span.offset;
                }
            }
        }
        if (receiver && !pack && type == type_symbol::error) {
            std::optional<std::size_t> owner;
            if (const auto* id = std::get_if<symbol_id>(&receiver->target); id && id->file_index == index)
                owner = context[*id].name_span.offset;
            if (const auto* local = std::get_if<binding_name>(&receiver->target)) owner = local->offset;
            auto intersect = [](json::array& common, const json::array& candidates) {
                auto omitted = std::ranges::remove_if(common, [&](const auto& item) {
                    return std::ranges::none_of(candidates, [&](const auto& other) {
                        return item.at("label") == other.at("label") && item.at("kind") == other.at("kind") &&
                               item.at("detail") == other.at("detail");
                    });
                });
                common.erase(omitted.begin(), omitted.end());
            };
            if (owner && file.parameter_types.contains(*owner)) {
                const auto& types = file.parameter_types.at(*owner);
                if (types.empty()) return {};
                auto common = member_completions(index, *types.begin());
                for (auto it = std::next(types.begin()); it != types.end(); ++it)
                    intersect(common, member_completions(index, *it));
                return common;
            }
            // Source annotations are available before the first instantiation.
            std::optional<source_span> annotation;
            if (const auto* id = std::get_if<symbol_id>(&receiver->target); owner && id && id->file_index == index) {
                if (const auto* param = std::get_if<parameter_symbol>(&context[*id].value)) {
                    for (const auto& arg : context.function_syntax(param->function).parameters)
                        if (arg.name.offset == *owner) annotation = arg.type;
                }
            } else if (owner) {
                for (std::size_t i = 0; i < unit.syntax.tree.root.index; ++i) {
                    const auto* local = std::get_if<variable_declaration>(&unit.syntax.tree.nodes[i].value);
                    if (local && local->name.offset == *owner) annotation = local->type;
                }
            }
            if (annotation) {
                const auto path = path_name(annotation->text(*file.text));
                bool ambiguous = false;
                const auto concrete = context.declarations.resolve(unit.scope, path, ambiguous);
                if (concrete != type_symbol::error) return member_completions(index, concrete);
                if (const auto it = unit.record_annotations.find(path); it != unit.record_annotations.end())
                    return member_completions(index, it->second);
                const auto open = path.find('<');
                if (open != path.npos) {
                    auto base = unit.scope.lookup(record_templates, path.substr(0, open), ambiguous);
                    if (base == record_templates.end()) return {};
                    std::optional<json::array> common;
                    for (std::size_t i = 0; i < files.size(); ++i) {
                        for (const auto& [node, info] : context.files[i].template_definitions) {
                            if (info.primary != base->second) continue;
                            const auto& record = std::get<native_type_declaration>(definition({ i, node }).value);
                            json::array candidates;
                            if (record.fields) for (const auto& field : *record.fields) {
                                const auto source = std::string_view(*files[i].text);
                                candidates.push_back(json::object{ { "label", field.name.text(source) }, { "kind", 5 },
                                    { "detail", path_name(field.type.text(source)) } });
                            }
                            if (common) intersect(*common, candidates);
                            else common = std::move(candidates);
                        }
                    }
                    return common;
                }
            }
            if (owner) {
                // For an unconstrained T, offer only members required elsewhere
                // on this exact binding and label them as dependent.
                json::array suggestions;
                std::set<std::string_view> seen;
                for (std::size_t j = 0; j < unit.syntax.tree.root.index; ++j) {
                    const auto* path = std::get_if<qualified_name_expression>(&unit.syntax.tree.nodes[j].value);
                    if (!path || !path->member.length || path->dot_offset == dot) continue;
                    const auto* use = file.name_at(path->qualifier.offset);
                    if (!use || use->target != receiver->target) continue;
                    const auto label = path->member.text(*file.text);
                    if (seen.insert(label).second)
                        suggestions.push_back(json::object{ { "label", label }, { "kind", 5 }, { "detail", "Dependent member used in this template" } });
                }
                return suggestions;
            }
        }
        if (pack) return json::array{ json::object{ { "label", "length" }, { "kind", 10 }, { "detail", "length: int (compile-time)" } } };
        if (type == type_symbol::error || before_word[last] == ')') {
            for (std::size_t j = 0; j < unit.syntax.tree.root.index; ++j) {
                const auto& node = unit.syntax.tree.nodes[j];
                if (end_of(node.span) != last + 1) continue;
                if (const auto* bound = unit.expression_for({ j }); bound && bound->type != type_symbol::error) {
                    type = bound->type;
                    scalar = bound->scalar;
                }
            }
        }
        if (type != type_symbol::error) return member_completions(index, type, scalar);
        return {};
    }

    json::array analysis::offset_fields(std::size_t index, std::string_view query) const {
        using enum token_kind;
        const auto tokens = parts(query, { 0, query.size() });
        auto path = tokens.size();
        while (path >= 2 && tokens[path - 1].kind == dot && tokens[path - 2].kind == identifier) path -= 2;
        if (path < 4 || tokens[1].kind != open_parenthesis || tokens[path - 1].kind != comma) return {};
        const auto start = tokens[2].span.offset;
        auto type = layout_type(index, query.substr(start, tokens[path - 1].span.offset - start));
        std::optional<std::size_t> offset = 0;
        for (; path < tokens.size(); path += 2) {
            if (!is_struct_type(type)) return {};
            const auto field = find_field(type, tokens[path].span.text(query));
            if (!field) return {};
            const auto layout = context.declarations.layout_of(type);
            if (offset && field->ordinal < layout.offsets.size()) *offset += layout.offsets[field->ordinal];
            else offset.reset();
            type = binding_type(*field);
        }
        if (!is_struct_type(type)) return {};
        json::array result;
        const auto& record = context.declarations.native_definition(type);
        const auto layout = context.declarations.layout_of(type);
        for (std::size_t i = 0; i < record.fields.size(); ++i) {
            const auto& [name, field_type] = record.fields[i];
            json::object item{ { "label", name }, { "kind", 5 }, { "detail", context.declarations.spelling(field_type) } };
            if (offset && i < layout.offsets.size()) item["labelDetails"] = json::object{ { "description", "byte offset " + std::to_string(*offset + layout.offsets[i]) } };
            result.push_back(std::move(item));
        }
        return result;
    }

    std::optional<analysis::argument_list> analysis::arguments_at(std::size_t index, std::size_t byte) const {
        using enum token_kind;
        const std::string_view text = *files[index].text;
        const auto& unit = context.files[index];
        for (const auto& comment : unit.syntax.lexical.comments) {
            if (comment.offset >= byte) break;
            const auto end = comment.offset + comment.length;
            if (byte < end || (byte == end && !text.substr(comment.offset, comment.length).ends_with("*/"))) return {};
        }
        // An unfinished '<' is often parsed as comparison. Only open an
        // argument list for a visible template, with the same adjacency rule
        // as the parser. Nested calls, literals and comments cannot add commas.
        std::size_t start = 0;
        const auto& tree = unit.syntax.tree;
        for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
            if (member.index >= tree.root.index || tree[member].span.offset >= byte) break;
            const auto& value = tree[member].value;
            if (std::holds_alternative<function_declaration>(value) || std::holds_alternative<variable_declaration>(value) ||
                std::holds_alternative<native_type_declaration>(value)) start = tree[member].span.offset;
        }
        const auto tokens = parts(text, { start, byte - start });
        struct level {
            token_kind closer;
            std::optional<argument_list> list;
        };
        std::vector<level> stack;
        std::optional<argument_list> closed;
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            const auto& token = tokens[i];
            const auto kind = token.kind;
            if (kind == unterminated_character || kind == unterminated_string) return {};
            if (kind == less || kind == open_parenthesis) {
                std::optional<argument_list> list;
                if (kind == open_parenthesis && i && (tokens[i - 1].kind == close_parenthesis || tokens[i - 1].kind == close_bracket || tokens[i - 1].kind == close_brace)) {
                    // The callee can be an expression, as in factory()(value).
                    const auto end = end_of(tokens[i - 1].span);
                    for (std::size_t j = 0; j < tree.root.index; ++j) {
                        const auto span = tree.nodes[j].span;
                        if (end_of(span) != end) continue;
                        const auto* value = unit.expression_for({ j });
                        if (value && is_function_pointer(value->type))
                            list = argument_list{ {}, 0, false, span.offset, nullptr, value->type, nullptr, node_id{ j } };
                    }
                } else if (kind == open_parenthesis && i && tokens[i - 1].kind == greater && closed) {
                    list = argument_list{ closed->source, 0, false, closed->name_offset };
                } else if (i && tokens[i - 1].kind == identifier &&
                           (kind != less || end_of(tokens[i - 1].span) == token.span.offset)) {
                    const auto id = tokens[i - 1].span;
                    auto start = i - 1;
                    while (start >= 2 && tokens[start - 1].kind == dot && tokens[start - 2].kind == identifier) start -= 2;
                    const auto offset = tokens[start].span.offset;
                    const auto path = path_name(text.substr(offset, end_of(id) - offset));
                    const auto* hit = files[index].name_at(id.offset);
                    if (!hit || !hit->declaration) {
                        const auto callback = hit ? binding_type(hit->target) : type_symbol::error;
                        const auto* layout = hit ? std::get_if<layout_site>(&hit->target) : nullptr;
                        const auto* operation = layout ? layout->operation : !hit ? layout_operation(path) : nullptr;
                        if (kind == open_parenthesis && is_function_pointer(callback))
                            list = argument_list{ {}, 0, false, id.offset, nullptr, callback };
                        else if (kind == open_parenthesis && operation && operation->name != "union")
                            list = argument_list{ {}, 0, false, id.offset, nullptr, type_symbol::error, operation };
                        else if (kind == less && hit && std::holds_alternative<binding_name>(hit->target) &&
                            [&] {
                                const auto binding = std::get<binding_name>(hit->target);
                                return files[binding.file_index].locals.at(binding.offset).kind == binding_kind::concept_name;
                            }()) list = argument_list{ {}, 0, true, id.offset };
                        else {
                            auto source = lookup_template(index, path);
                            if (hit) {
                                const auto* target = std::get_if<symbol_id>(&hit->target);
                                const auto* fn = target ? std::get_if<function_symbol>(&context[*target].value) : nullptr;
                                if (fn && (kind == open_parenthesis || context.function_syntax(*target).owner.length))
                                    source = primary_of(hit->target).value_or(template_source{ target->file_index, fn->declaration.index });
                            }
                            // A failed method call has no qualified path to look up here.
                            // Use the binder's candidates without inventing a definition.
                            if (!hit && kind == open_parenthesis) {
                                const auto& unresolved = files[index].unresolved_overloads;
                                if (const auto it = unresolved.find(end_of(id)); it != unresolved.end()) source = it->second;
                            }
                            if (!source && kind == open_parenthesis) {
                                bool ambiguous = false;
                                const auto fn = context.lookup_call(unit.scope, path, ambiguous);
                                if (!ambiguous && fn != context.functions.end() && !context.function_overloads(fn->second).empty())
                                    source = context.function_source(fn->second);
                            }
                            if (source) list = argument_list{ *source, 0, kind == less, id.offset };
                        }
                        if (kind == open_parenthesis && start == i - 1) {
                            const auto prefix = text.substr(0, id.offset);
                            const auto begin = prefix.find_last_of(";{}\r\n") + 1;
                            const bool statement = prefix.find_first_not_of(" \t", begin) == prefix.npos;
                            const auto gap = text.substr(end_of(id), token.span.offset - end_of(id));
                            const auto* bound = hit ? std::get_if<const assembly_opcode*>(&hit->target) : nullptr;
                            if (bound) list = argument_list{ {}, 0, false, id.offset, *bound };
                            else if (path == register_operand_name && !stack.empty() && stack.back().list &&
                                     stack.back().list->accepts_register()) {
                                list = argument_list{ {}, 0, false, id.offset };
                                list->register_position = stack.back().list->position;
                            }
                            else if (statement && !hit && !list && gap.find_first_of("\r\n") == gap.npos) {
                                // The parser has no instruction node until the closing parenthesis.
                                if (const auto* op = visible_instruction(context.files[index].scope, path))
                                    list = argument_list{ {}, 0, false, id.offset, op };
                            }
                        }
                    }
                }
                if (kind == open_parenthesis || list) stack.push_back({ kind == less ? greater : close_parenthesis, list });
            } else if (kind == open_bracket || kind == open_brace) {
                stack.push_back({ kind == open_bracket ? close_bracket : close_brace, {} });
            } else if (kind == comma && !stack.empty() && stack.back().list) {
                ++stack.back().list->position;
                stack.back().list->argument_label = {};
            } else if (kind == colon && i && tokens[i - 1].kind == identifier && !stack.empty() && stack.back().list) {
                auto& list = *stack.back().list;
                if (!list.source || list.template_arguments) continue;
                list.argument_label = tokens[i - 1].span.text(text);
            } else if (kind == semicolon || kind == function_keyword) {
                stack.clear();
            } else if (kind == greater || kind == close_parenthesis || kind == close_bracket || kind == close_brace) {
                closed.reset();
                if (!stack.empty() && kind == stack.back().closer) {
                    if (kind == greater) closed = stack.back().list;
                    stack.pop_back();
                }
            }
        }
        return stack.empty() ? std::nullopt : stack.back().list;
    }

    std::optional<type_symbol> analysis::template_value_type(const argument_list& list) const {
        if (!list.source) return {};
        const auto parameters = patterns(definition(*list.source));
        if (parameters.empty()) return {};
        const auto& param = parameters[std::min(list.position, parameters.size() - 1)];
        const auto index = list.source->file_index;
        if (!param.value_type || param.value_type->text(*files[index].text).contains('<')) return {};
        bool ambiguous = false;
        return context.declarations.resolve(context.files[index].scope,
            path_name(param.value_type->text(*files[index].text)), ambiguous);
    }

    json::value analysis::signature_help(std::size_t index, std::size_t byte) const {
        auto list = arguments_at(index, byte);
        if (!list) return nullptr;
        if (list->register_position) {
            json::object item{
                { "label", register_of.name },
                { "parameters", json::array{ json::object{ { "label", "name" } } } },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.description(register_of) } } }
            };
            return json::object{ { "signatures", json::array{ std::move(item) } },
                                 { "activeSignature", 0 }, { "activeParameter", 0 } };
        }
        if (list->instruction) return instruction_help(*list->instruction, list->position);
        if (list->layout || is_function_pointer(list->callback)) return native_signature_help(index, *list);
        // Inside '<...>' labels always describe the primary's parameters.
        // Inside '(...)' use the selected constructor or function when known.
        const auto* hit = files[index].name_at(list->name_offset);
        if (!list->source) {
            if (!list->template_arguments) return nullptr;
            if (const auto* local = hit ? std::get_if<binding_name>(&hit->target) : nullptr) {
                const auto& file = files[local->file_index];
                const auto& binding = file.locals.at(local->offset);
                for (const auto& decl : context.files[local->file_index].syntax.tree.concepts) {
                    if (decl.name.offset != local->offset || decl.patterns.empty()) continue;
                    json::array params;
                    for (const auto& p : decl.patterns)
                        params.push_back(json::object{ { "label", p.spelling.text(*file.text) } });
                    const auto active = std::min(list->position, params.size() - 1);
                    json::object item{ { "label", binding.detail }, { "parameters", std::move(params) } };
                    return json::object{ { "signatures", json::array{ std::move(item) } },
                        { "activeSignature", 0 }, { "activeParameter", active } };
                }
            }
            return nullptr;
        }
        json::array signatures;
        auto append = [&](const name_target* selected) {
            const auto* selected_id = selected ? std::get_if<symbol_id>(selected) : nullptr;
            const auto source = selected_id && std::holds_alternative<function_symbol>(context[*selected_id].value)
                ? context.function_source(*selected_id)
                : selected ? template_origin(*selected).value_or(*list->source) : *list->source;
            const auto& node = definition(source);
            const std::string_view text = *files[source.file_index].text;
            auto label = template_header(source);
            auto position = list->position;
            json::array params;
            auto add = [&](std::string parameter) {
                params.push_back(json::object{ { "label", parameter } });
            };
            if (list->template_arguments) {
                for (const auto& param : patterns(node)) {
                    if (param.implicit) {
                        const auto& parameters = std::get<function_declaration>(node.value).parameters;
                        const auto it = std::ranges::find_if(parameters, [&](const auto& p) { return p.name.offset == param.spelling.offset; });
                        if (it != parameters.end()) add(std::string(it->name.text(text)));
                        continue;
                    }
                    if (std::holds_alternative<function_declaration>(node.value)) {
                        const auto end = end_of(param.value_type.value_or(param.spelling));
                        auto item = std::string(text.substr(param.spelling.offset, end - param.spelling.offset));
                        if (param.pack) item += "...";
                        add(std::move(item));
                    } else add(pattern_label(param, text));
                }
            } else if (const auto* fn = std::get_if<function_declaration>(&node.value)) {
                if (!list->argument_label.empty()) {
                    for (std::size_t j = fn->has_receiver(); j < fn->parameters.size(); ++j) {
                        if (fn->parameters[j].name.text(text) == list->argument_label) position = j - fn->has_receiver();
                    }
                }
                const auto id = selected_id ? std::optional{ *selected_id } : context.files[source.file_index].symbol_for({ source.node_index });
                if (id && fn->patterns.empty() && !context.function_overloads(*id).empty()) {
                    label = signature(*id, signature_format::declaration);
                    const auto& parameters = std::get<function_symbol>(context[*id].value).parameters;
                    for (auto parameter : std::span(parameters).subspan(fn->has_receiver())) add(signature(parameter));
                } else if (id && context.files[id->file_index].function_arguments.contains(id->index)) {
                    const auto info = context.files[source.file_index].template_definitions.find(source.node_index);
                    if (info == context.files[source.file_index].template_definitions.end() || !info->second.constrained)
                        label = signature(*id);
                    const auto& parameters = std::get<function_symbol>(context[*id].value).parameters;
                    for (auto parameter : std::span(parameters).subspan(fn->has_receiver() ? 1 : 0)) add(signature(parameter));
                } else {
                    for (const auto& param : fn->parameters) {
                        if (!param.name.length) continue;
                        if (param.inferred_type) {
                            add(std::string(param.name.text(text)));
                            continue;
                        }
                        const auto end = param.default_value ? context.files[source.file_index].syntax.tree[*param.default_value].span : param.type;
                        auto item = std::string(text.substr(param.name.offset, end_of(end) - param.name.offset));
                        if (param.pack) item += "...";
                        add(std::move(item));
                    }
                }
            } else {
                const auto& record = std::get<native_type_declaration>(node.value);
                const auto* type = selected ? std::get_if<type_symbol>(selected) : nullptr;
                const auto* instance = type && is_native_type(*type) ? &context.declarations.native_definition(*type) : nullptr;
                if (instance) {
                    const auto& args = context.files[instance->file_index].record_arguments;
                    const auto it = args.find(*type);
                    label = it == args.end() ? instance->name : instance_name(record.name.text(text), it->second);
                }
                label += "(";
                for (std::size_t i = 0; record.fields && i < record.fields->size(); ++i) {
                    const auto& field = record.fields->at(i);
                    auto item = std::string(field.name.text(text)) + ": ";
                    item += instance ? context.declarations.spelling(instance->fields.at(i).second) : std::string(field.type.text(text));
                    if (i) label += ", ";
                    label += item;
                    add(std::move(item));
                }
                label += ")";
            }
            const auto active = params.empty() ? 0 : std::min(position, params.size() - 1);
            json::object item{ { "label", label }, { "parameters", std::move(params) }, { "activeParameter", active } };
            attach_documentation(item, source.file_index, node.span);
            if (!std::ranges::contains(signatures, json::value(item))) signatures.push_back(std::move(item));
        };
        if (list->template_arguments) append(nullptr);
        else if (hit && !hit->selections.empty()) {
            for (const auto& selection : hit->selections) append(&selection);
        } else {
            append(hit ? &hit->target : nullptr);
            if (const auto primary = context.files[list->source->file_index].symbol_for({ list->source->node_index })) {
                for (const auto overload : context.function_overloads(*primary)) {
                    if (overload == *primary) continue;
                    const name_target candidate = overload;
                    append(&candidate);
                }
            }
            const auto* id = hit ? std::get_if<symbol_id>(&hit->target) : nullptr;
            const bool concrete = hit && (std::holds_alternative<type_symbol>(hit->target) ||
                (id && context.files[id->file_index].function_arguments.contains(id->index)));
            if (!concrete) {
                // An unfinished argument list may not have a selected instance yet.
                for (std::size_t i = 0; i < files.size(); ++i) {
                    for (const auto& [node, info] : context.files[i].template_definitions) {
                        const template_source source{ i, node };
                        if (source == *list->source) continue;
                        if (info.primary != *list->source) {
                            const auto* fn = std::get_if<function_declaration>(&definition(source).value);
                            const auto* base = std::get_if<function_declaration>(&definition(*list->source).value);
                            if (!fn || !base || info.primary != source) continue;
                            const auto id = context.files[i].symbol_for({ node });
                            const auto other = context.files[list->source->file_index].symbol_for({ list->source->node_index });
                            if (!id || !other || context[*id].name != context[*other].name) continue;
                        }
                        const name_target candidate = source;
                        append(&candidate);
                    }
                }
            }
        }
        const auto active = signatures.front().at("activeParameter").to_number<std::size_t>();
        return json::object{ { "signatures", std::move(signatures) }, { "activeSignature", 0 }, { "activeParameter", active } };
    }

    std::string analysis::constant_text(type_symbol type, const constant_value& constant) const {
        const auto& decls = context.declarations;
        auto value = [&](auto&& self, type_symbol type, const constant_value& constant) -> std::string {
            if (const auto* n = std::get_if<std::int32_t>(&constant)) {
                if (is_enum_type(type)) {
                    const auto& entry = decls.definition(type);
                    if (*n >= 0 && static_cast<std::size_t>(*n) < entry.members.size()) return entry.name + "." + entry.members[*n];
                }
                return std::to_string(*n);
            }
            if (const auto* n = std::get_if<sized_integer>(&constant)) return n->decimal;
            if (const auto* flag = std::get_if<bool>(&constant)) return *flag ? "true" : "false";
            if (const auto* real = std::get_if<double>(&constant)) {
                char buffer[64];
                const auto result = std::to_chars(buffer, buffer + sizeof(buffer), *real);
                std::string number(buffer, result.ptr);
                if (number.find_first_of(".eE") == number.npos) number += ".0";
                return number;
            }
            if (const auto* str = std::get_if<constant_string>(&constant)) {
                if (type != type_symbol::string) return decls.spelling(type) + "(" + std::to_string((*str)->size() / stride(text_unit(type))) + " units)";
                return json::serialize(json::value(**str));
            }
            if (const auto* address = std::get_if<static_address>(&constant)) {
                if (!address->file) return "nullptr";
                return "&" + context[symbol_id{ *address->file, address->symbol }].name;
            }
            if (const auto* record = std::get_if<constant_array>(&constant)) {
                if (is_optional(type)) {
                    const auto& items = (*record)->elements;
                    return items.empty() ? "none" : self(self, element_type(type), items.front());
                }
                const bool array = is_fixed_array(type) || is_array_type(type);
                if (!array && !is_struct_type(type)) return decls.spelling(type);
                auto result = array ? std::string("{") : decls.spelling(type) + "(";
                const auto& items = (*record)->elements;
                for (std::size_t i = 0; i < items.size(); ++i) {
                    if (i) result += ", ";
                    const auto field = is_array_type(type) ? element_type(type) :
                        array ? fixed_element(type) : decls.native_definition(type).fields.at(i).second;
                    result += self(self, field, items[i]);
                }
                return result + (array ? "}" : ")");
            }
            return decls.spelling(type);
        };
        return value(value, type, constant);
    }

    std::string analysis::instance_name(std::string_view name, std::span<const template_argument> arguments) const {
        const auto& decls = context.declarations;
        std::string result(name);
        result += "<";
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            if (i) result += ", ";
            const auto& arg = arguments[i];
            if (arg.read_only && !is_pointer(arg.type)) result += "view ";
            if (arg.scalar && std::holds_alternative<std::monostate>(arg.value)) result += decls.scalars[*arg.scalar].name;
            else result += constant_text(arg.type, arg.value);
            if (arg.read_only && is_pointer(arg.type)) result += " view";
        }
        return result + ">";
    }
} // namespace jvav
