#include <library_roles.h>
#include <analysis.h>
#include <code_analysis/binding/semantics.h>
#include <code_analysis/standard_library.h>

#include <algorithm>
#include <charconv>
#include <iterator>
#include <ranges>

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
            if (const auto* alias = std::get_if<scalar_declaration>(&node.value)) return alias->patterns;
            return {};
        }

        std::span<const template_pattern> argument_patterns(const syntax_node& node) {
            const auto all = patterns(node);
            const auto* fn = std::get_if<function_declaration>(&node.value);
            if (!fn || !fn->owner.length || fn->is_static || fn->extension || fn->constructor != constructor_kind::none) return all;
            return all.subspan(std::ranges::find_if(all, [&](const auto& p) { return p.spelling.offset >= fn->name.offset; }) - all.begin());
        }

        std::string pattern_label(const template_pattern& pattern, std::string_view text) {
            auto result = std::string(pattern.value_parameter ? "val " : "");
            result += pattern.spelling.text(text);
            if (pattern.annotation) result += ": " + std::string(pattern.annotation->text(text));
            if (pattern.pack) result += "...";
            return result;
        }

        std::string_view trim(std::string_view text) {
            text.remove_prefix(std::min(text.size(), text.find_first_not_of(" \t\r\n")));
            return text.substr(0, text.find_last_not_of(" \t\r\n") + 1);
        }

        // The editor may have only a partial expression and no imports yet.
        // Derive import suggestions from the same defaults the binder will see.
        const auto& iterable_defaults() {
            static const auto methods = [] {
                std::vector<std::pair<std::string_view, std::string_view>> result;
                for (const auto& source : all_library_sources()) {
                    if (std::string_view(source.path) != library_roles::iteration_action_path) continue;
                    const auto text = source.text;
                    const auto parsed = parse_sources({&text, 1}, lexer_options{.worker_count = 1});
                    const auto& tree = parsed.front().tree;
                    for (const auto& decl : tree.interfaces) {
                        if (std::ranges::none_of(decl.defaults, [&](auto node) {
                            return std::get<function_declaration>(tree[node].value).name.text(text) == library_roles::iteration_action;
                        })) continue;
                        for (auto id : decl.defaults) {
                            const auto& fn = std::get<function_declaration>(tree[id].value);
                            if (fn.visibility != member_visibility::public_ || fn.unsafe_call || !fn.body()) continue;
                            const auto start = tree[id].span.offset;
                            result.emplace_back(fn.name.text(text), trim(text.substr(start, tree[*fn.body()].span.offset - start)));
                        }
                    }
                }
                return result;
            }();
            return methods;
        }

        // Before instantiation only a direct constructor supplies a reliable
        // receiver type. A generic factory can return an unrelated type.
        std::optional<source_span> local_type(const compilation_context& context, const compilation_unit_result& unit, const variable_declaration& local, std::string_view text) {
            if (local.type) return local.type;
            const auto& tree = unit.syntax.tree;
            if (local.initializer.index >= tree.nodes.size()) return {};
            const auto& init = tree[local.initializer];
            const auto* call = std::get_if<call_expression>(&init.value);
            if (!call || call->method || call->invoke_value || call->template_arguments.empty() || !call->name.length) return {};
            bool ambiguous = false;
            if (context.lookup_call(unit.scope, path_name(call->name.text(text)), ambiguous) != context.functions.end() || ambiguous) return {};
            const auto end = text.find('>', end_of(tree[call->template_arguments.back()].span));
            if (end == text.npos || end >= end_of(init.span) || end < end_of(call->name)) return {};
            return source_span{call->name.offset, end + 1 - call->name.offset};
        }

        template<typename Visitor>
        void visit_record_methods(const compilation_unit_result& unit, source_span owner, const member_access_scope& access, Visitor visit) {
            const auto& tree = unit.syntax.tree;
            for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                if (node.index >= tree.root.index) break;
                const auto* fn = std::get_if<function_declaration>(&tree[node].value);
                if (!fn || fn->owner.offset != owner.offset || !fn->has_receiver() || fn->extension || fn->template_origin ||
                    fn->destructor || fn->is_lambda || !fn->accessor_name.empty() || fn->constructor != constructor_kind::none ||
                    fn->overloaded_operator != token_kind::bad_token) continue;
                if (const auto id = unit.symbol_for(node); id && access.allows(*id)) visit(*id, *fn, node);
            }
        }
    }

    const syntax_node& analysis::definition(template_source source) const {
        return context.files.at(source.file_index).syntax.tree.nodes.at(source.node_index);
    }

    bool analysis::abbreviated_template(template_source source) const {
        const auto* fn = std::get_if<function_declaration>(&definition(source).value);
        return fn && !fn->patterns.empty() && std::ranges::all_of(fn->patterns, &template_pattern::implicit);
    }

    compilation_unit_result::member_template analysis::bind_method_template(symbol_id id, type_symbol receiver) const {
        compilation_unit_result::member_template result{ id, {} };
        const auto& syntax = context.function_syntax(id);
        if (!syntax.method_template() || !is_native_type(receiver)) return result;
        const auto type = context.declaring_receiver(receiver, id);
        const auto& args = context.declarations.native_definition(type).type_arguments;
        for (std::size_t i = 0; i < std::min(args.size(), syntax.patterns.size()); ++i) {
            const auto& pattern = syntax.patterns[i];
            if (pattern.spelling.offset >= syntax.name.offset) break;
            if (std::holds_alternative<std::monostate>(args[i].value))
                result.types.emplace(pattern.spelling.text(*files[id.file_index].text), args[i].type);
        }
        return result;
    }

    std::string analysis::method_template_header(const compilation_unit_result::member_template& method, std::optional<source_span> part) const {
        const auto source = context.function_source(method.id);
        const auto& node = definition(source);
        const auto& fn = std::get<function_declaration>(node.value);
        const std::string_view text = *files[source.file_index].text;
        auto label = part ? std::string(part->text(text)) : template_header(source);
        const auto first = part ? part->offset : node.span.offset;
        // Change only type annotations. A default expression or a parameter
        // may spell the same identifier as an associated type.
        auto replace = [&](source_span type) {
            if (type.offset < first || end_of(type) > first + label.size()) return;
            for (const auto& token : parts(text, type) | std::views::reverse) {
                if (token.kind != token_kind::identifier) continue;
                const auto it = method.types.find(token.span.text(text));
                if (it != method.types.end() && it->second != type_symbol::error)
                    label.replace(token.span.offset - first, token.span.length, context.declarations.spelling(it->second));
            }
        };
        if (fn.return_type) replace(*fn.return_type);
        for (const auto& param : fn.parameters | std::views::reverse)
            if (param.name.length && !param.inferred_type) replace(param.type);
        return label;
    }

    std::string_view analysis::record_prefix(const native_type_declaration& record) {
        if (record.is_interface) return "interface ";
        if (!record.variants.empty()) return "enum ";
        if (record.is_class) return "class ";
        if (record.is_union) return "union ";
        return "struct ";
    }

    std::string analysis::template_header(template_source source) const {
        const auto& node = definition(source);
        const std::string_view text = *files[source.file_index].text;
        if (std::holds_alternative<scalar_declaration>(node.value)) return std::string(trim(node.span.text(text)));
        if (const auto* fn = std::get_if<function_declaration>(&node.value)) {
            if (fn->constructor != constructor_kind::none) {
                // Synthesized constructor bodies start at the type name, so
                // their source prefix cannot serve as a signature.
                auto result = fn->owner_name(text);
                for (std::size_t i = 0; i < fn->patterns.size(); ++i) {
                    result += i ? ", " : "<";
                    result += pattern_label(fn->patterns[i], text);
                }
                if (!fn->patterns.empty()) result += ">";
                result += '(';
                for (std::size_t i = 0; i < fn->parameters.size(); ++i) {
                    const auto& p = fn->parameters[i];
                    if (i) result += ", ";
                    if (p.reference) result += p.borrow == borrow_kind::mut ? "mut ref " : "ref ";
                    else if (fn->constructor == constructor_kind::move) result += "move ";
                    else if (p.borrow == borrow_kind::view) result += "view ";
                    else if (p.borrow == borrow_kind::mut) result += "mut ";
                    result += p.name.text(text);
                    if (p.type.length) result += ": " + std::string(p.type.text(text));
                    if (p.default_value) result += " = " + std::string(context.files[source.file_index].syntax.tree[*p.default_value].span.text(text));
                }
                return result + ')';
            }
            if (!fn->body() || fn->dynamic_dispatch) return std::string(trim(node.span.text(text)));
            const auto end = context.files[source.file_index].syntax.tree[*fn->body()].span.offset;
            return std::string(trim(text.substr(node.span.offset, end - node.span.offset)));
        }
        const auto& record = std::get<native_type_declaration>(node.value);
        std::string result{record_prefix(record)};
        result += record.local_name(text);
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
            if (!entry.object && context.files[entry.file_index].template_definitions.contains(entry.node_index))
                return template_source{ entry.file_index, entry.node_index };
        }
        return {};
    }

    bool analysis::same_field(const name_target& first, const name_target& second) const {
        const auto* field = std::get_if<field_name>(&first);
        const auto* other = std::get_if<field_name>(&second);
        if (field && other) {
            return field->owner == other->owner &&
                field->mapped == other->mapped &&
                field->property == other->property &&
                field->ordinal == other->ordinal;
        }
        const auto* parameter = std::get_if<symbol_id>(field ? &second : &first);
        if (!field) field = other;
        if (!field || !parameter || parameter->file_index != field->owner.file_index) return false;
        // A promoted constructor parameter and a field share a declaration.
        // Secondary constructors may choose their own argument labels.
        if (!std::holds_alternative<parameter_symbol>(context[*parameter].value)) return false;
        const auto& record = std::get<native_type_declaration>(definition(field->owner).value);
        const auto span = field->declaration(record).name;
        return span.length && span.offset == context[*parameter].name_span.offset;
    }

    bool analysis::references(const occurrence& hit, const occurrence& query) const {
        if (hit.refers_to(query)) return true;
        for (const auto& selection : hit.selections) {
            if (references({ hit.span, selection, false }, query)) return true;
        }
        for (const auto& selection : query.selections) {
            if (references(hit, { query.span, selection, false })) return true;
        }
        if (std::holds_alternative<field_name>(hit.target) || std::holds_alternative<field_name>(query.target))
            return same_field(hit.target, query.target);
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

    std::string analysis::hover_type_names(std::string text) const {
        using enum token_kind;
        if (!text.contains('.')) return text;

        // Match declared types inside compound spellings. Keep member suffixes
        // such as the enum case in a throws clause, and leave literals intact.
        const auto tokens = parts(text, { 0, text.size() });
        std::string result;
        std::size_t copied = 0;
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            if (tokens[i].kind != identifier) continue;
            const auto start = tokens[i].span.offset;
            while (i + 2 < tokens.size() && tokens[i + 1].kind == dot && tokens[i + 2].kind == identifier) {
                i += 2;
                const auto path = path_name(std::string_view(text).substr(start, end_of(tokens[i].span) - start));
                if (!context.declarations.types.contains(path) && !record_templates.contains(path)) continue;
                result.append(text, copied, start - copied);
                copied = tokens[i].span.offset;
                break;
            }
        }
        if (!copied) return text;
        result.append(text, copied);
        return result;
    }

    void analysis::index_type_names(std::size_t index, source_span span) const {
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
            if (const auto it = unit.scope.lookup(concept_names, path, ambiguous); !ambiguous && it != concept_names.end()) {
                file.names.push_back({ id, it->second, false });
                continue;
            }
            if (i + 1 < tokens.size() && tokens[i + 1].kind == less) {
                if (const auto alias = unit.scope.lookup(scalar_templates, path, ambiguous); !ambiguous && alias != scalar_templates.end()) {
                    const auto origin = alias->second;
                    const auto& decl = std::get<scalar_declaration>(definition(origin).value);
                    file.names.push_back({ id, binding_name{ origin.file_index, decl.name.offset }, false });
                    continue;
                }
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
            if (path == "bitfloat" && i + 1 < tokens.size() && tokens[i + 1].kind == open_parenthesis) {
                for (auto j = i + 2; j < tokens.size() && j <= i + 9; ++j) {
                    if (tokens[j].kind != close_parenthesis) continue;
                    const auto name = path_name(text.substr(start, end_of(tokens[j].span) - start));
                    if (const auto it = unit.record_annotations.find(name); it != unit.record_annotations.end()) type = it->second;
                    break;
                }
            }
            if ((path == "bitint" || path == "ubitint") && i + 3 < tokens.size() && tokens[i + 1].kind == open_parenthesis)
                type = lookup_type(path_name(text.substr(start, end_of(tokens[i + 3].span) - start)));
            if (type != type_symbol::error) {
                file.names.push_back({ id, type, false });
                continue;
            }
            if (path.contains('.') && i >= 2)
                index_enum_member(index, path.substr(0, path.rfind('.')), tokens[i - 2].span, id);
        }
    }

    void analysis::index_enum_member(std::size_t index, std::string_view qualifier, source_span type_name, source_span member) const {
        bool ambiguous = false;
        const auto type = context.declarations.resolve(context.files[index].scope, qualifier, ambiguous);
        if (ambiguous || !is_enum_type(type)) return;
        auto& file = files[index];
        file.names.push_back({ type_name, type, false });
        const auto& members = context.declarations.definition(type).members;
        const auto found = std::ranges::find(members, member.text(*file.text));
        if (found != members.end())
            file.names.push_back({ member, enum_member{ type, static_cast<std::size_t>(found - members.begin()) }, false });
    }

    void analysis::index_templates(std::size_t index) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        auto& file = files[index];
        const std::string_view text = *file.text;
        auto declare = [&](template_binding binding) {
            if (!binding.name.length) return;
            const auto name = binding.name;
            // Primary constructors repeat the enclosing type's parameters
            // with a shorter scope. Keep the full source declaration.
            auto [it, inserted] = file.locals.try_emplace(name.offset, std::move(binding));
            if (!inserted && it->second.kind == binding.kind && binding.scope.length > it->second.scope.length)
                it->second.scope = binding.scope;
            file.names.push_back({ name, binding_name{ index, name.offset }, true });
        };

        const bool scan_constraints = !concept_names.empty() && (text.contains('<') || text.contains(" is ") || text.contains("where"));
        const auto file_tokens = scan_constraints || !tree.interfaces.empty() ? parts(text, { 0, text.size() }) : std::vector<part>{};
        for (const auto& decl : tree.interfaces) {
            if (!decl.structural || !decl.name.length) continue;
            const auto first = std::ranges::lower_bound(file_tokens, decl.name.offset, {}, [](const part& token) { return token.span.offset; });
            const auto brace = std::find_if(first, file_tokens.end(), [](const part& token) { return token.kind == token_kind::open_brace; });
            const auto header_end = brace == file_tokens.end() ? end_of(decl.name) : brace->span.offset;
            const auto header = trim(text.substr(decl.name.offset, header_end - decl.name.offset));
            auto last = brace;
            unsigned depth = 0;
            while (last != file_tokens.end()) {
                const auto kind = (last++)->kind;
                if (kind == token_kind::open_brace) ++depth;
                if (kind == token_kind::close_brace && !--depth) break;
            }
            const source_span scope{ decl.name.offset, brace == file_tokens.end() ? decl.name.length : end_of(std::prev(last)->span) - decl.name.offset };
            declare({ decl.name, scope, binding_kind::interface_name, "concept interface " + std::string(header) });
            std::map<std::string_view, source_span> parameters;
            for (const auto& pattern : decl.patterns) {
                const auto name = pattern.spelling;
                parameters.emplace(name.text(text), name);
                declare({ name, scope, binding_kind::type, pattern_label(pattern, text), pattern.pack });
            }
            for (const auto& param : decl.associated) {
                parameters.emplace(param.name.text(text), param.name);
                declare({ param.name, scope, binding_kind::type, "type " + std::string(param.name.text(text)) + ": " + std::string(param.type.text(text)) });
                index_type_names(index, param.type);
            }
            for (const auto& requirement : decl.requirements) {
                for (const auto& param : requirement.parameters) index_type_names(index, param.type);
                if (requirement.return_type) index_type_names(index, *requirement.return_type);
            }
            for (auto it = brace; it != last; ++it) {
                if (it->kind != token_kind::identifier || it == brace || std::prev(it)->kind == token_kind::dot) continue;
                const auto param = parameters.find(it->span.text(text));
                if (param != parameters.end() && param->second.offset < it->span.offset)
                    file.names.push_back({ it->span, binding_name{ index, param->second.offset }, false });
            }
        }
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
        if (scan_constraints) {
            for (std::size_t i = 0; i + 1 < file_tokens.size(); ++i) {
                const auto& token = file_tokens[i];
                if (token.kind != token_kind::identifier) continue;
                auto first = i;
                while (first >= 2 && file_tokens[first - 1].kind == token_kind::dot &&
                       file_tokens[first - 2].kind == token_kind::identifier) first -= 2;
                const auto previous = first ? file_tokens[first - 1].span.text(text) : std::string_view{};
                if (file_tokens[i + 1].kind != token_kind::less && previous != "is" && previous != "where") continue;
                const source_span path{ file_tokens[first].span.offset, end_of(token.span) - file_tokens[first].span.offset };
                bool ambiguous = false;
                const auto it = unit.scope.lookup(concept_names, path_name(path.text(text)), ambiguous);
                if (!ambiguous && it != concept_names.end() && it->second != binding_name{ index, token.span.offset })
                    file.names.push_back({ token.span, it->second, false });
            }
        }

        // Keep source scopes available even when nobody instantiates this
        // template. Copies of a loop body must not duplicate its occurrences.
        std::map<std::pair<std::size_t, std::string_view>, field_name> own_fields;
        for (const auto& [node, info] : unit.template_definitions) {
            const auto* record = std::get_if<native_type_declaration>(&tree.nodes[node].value);
            if (!record || !record->fields) continue;
            for (std::size_t k = 0; k < record->fields->size(); ++k) {
                const auto name = record->fields->at(k).name;
                if (name.length) own_fields.emplace(std::pair{record->name.offset, name.text(text)}, field_name{{index, node}, k});
            }
        }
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
            const auto* alias = std::get_if<scalar_declaration>(&node.value);
            const auto name = fn ? fn->name : alias ? alias->name : std::get<native_type_declaration>(node.value).name;
            if (alias) declare({ name, node.span, binding_kind::alias, template_header({index, root.index}) });
            for (const auto& pattern : list) {
                const auto span = pattern.spelling;
                const auto parameter = std::ranges::find(introduced, span.offset, &source_span::offset);
                if (parameter != introduced.end()) {
                    const auto id = *parameter;
                    const auto kind = pattern.value_parameter ? binding_kind::value : binding_kind::type;
                    auto detail = pattern.annotation ? pattern_label(pattern, text) : std::string(id.text(text)) + (pattern.pack ? "..." : "");
                    declare({ id, node.span, kind, std::move(detail), pattern.pack });
                } else if (span.length) {
                    index_type_names(index, span);
                }
                if (pattern.annotation) index_type_names(index, *pattern.annotation);
                if (pattern.default_type) index_type_names(index, *pattern.default_type);
            }

            std::map<std::string_view, symbol_id> params;
            if (fn && unit.symbol_for(root)) {
                const auto& signature = std::get<function_symbol>(context[*unit.symbol_for(root)].value);
                for (const auto id : signature.parameters) params.emplace(context[id].name, id);
            }
            std::vector<source_span> scopes{ node.span };
            std::map<std::size_t, source_span> local_types;
            for (auto j = root.index; j > begin;) {
                const auto& syntax = tree.nodes[--j];
                while (scopes.size() > 1 && syntax.span.offset < scopes.back().offset) scopes.pop_back();
                if (std::holds_alternative<block_statement>(syntax.value) || std::holds_alternative<for_statement>(syntax.value)) {
                    scopes.push_back(syntax.span);
                } else if (const auto* lambda = std::get_if<lambda_expression>(&syntax.value)) {
                    const auto& decl = std::get<function_declaration>(tree[lambda->declaration].value);
                    for (const auto& param : decl.parameters) {
                        if (mamba::symbol::implicit_local_name(param.name.text(text))) continue;
                        auto detail = std::string(param.name.text(text));
                        if (param.type.length) detail += ": " + std::string(param.type.text(text));
                        declare({ param.name, syntax.span, binding_kind::closure_parameter, std::move(detail), false, false });
                    }
                } else if (const auto* loop = std::get_if<pack_iteration>(&syntax.value)) {
                    declare({ loop->element, tree[loop->body].span, binding_kind::pack_item,
                              std::string(loop->element.text(text)) + " in " + std::string(loop->pack.text(text)) });
                } else if (const auto* local = std::get_if<variable_declaration>(&syntax.value)) {
                    if (local->constructing || local->argument_storage || local->ignored_binding || mamba::symbol::implicit_local_name(local->name.text(text))) continue;
                    const auto start = end_of(syntax.span);
                    const auto end = std::max(start, end_of(scopes.back()));
                    const bool immutable = local->keyword == token_kind::val_keyword;
                    auto detail = std::string(immutable ? "val " : "var ") + std::string(local->name.text(text));
                    if (local->type) detail += ": " + std::string(local->type->text(text));
                    if (const auto type = local_type(context, unit, *local, text)) local_types.emplace(local->name.offset, *type);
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
            // Later, index_selections replaces these provisional targets.
            auto index_member = [&](source_span receiver_type, source_span member) {
                if (!member.length) return;
                const auto path = path_name(receiver_type.text(text));
                bool ambiguous = false;
                const auto open = path.find('<');
                const auto base = unit.scope.lookup(record_templates, path.substr(0, open), ambiguous);
                if (open == path.npos || ambiguous || base == record_templates.end()) return;
                std::vector<name_target> fields;
                const auto access = access_scope(index, unit.symbol_for(root));
                for (std::size_t i = 0; i < files.size(); ++i) {
                    for (const auto& [node_index, definition_info] : context.files[i].template_definitions) {
                        if (definition_info.primary != base->second) continue;
                        const template_source source{ i, node_index };
                        const auto& record = std::get<native_type_declaration>(definition(source).value);
                        visit_record_methods(context.files[i], record.name, access, [&](symbol_id id, const function_declaration& method, node_id) {
                            if (method.name.text(*files[i].text) == member.text(text)) fields.emplace_back(id);
                        });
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
                // Constructors build a local 'this' even though their symbol is static.
                if (word == "this" && fn && !fn->extension && (fn->has_receiver() || fn->constructor != constructor_kind::none) &&
                    j + 2 < tokens.size() && tokens[j + 1].kind == token_kind::dot) {
                    const auto member = tokens[j + 2].span;
                    const auto field = own_fields.find({fn->owner.offset, member.text(text)});
                    if (field != own_fields.end()) file.names.push_back({ member, field->second, false });
                }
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
                    else if (j + 2 < tokens.size() && tokens[j + 1].kind == token_kind::dot && tokens[j + 2].kind == token_kind::identifier) {
                        const auto type = local_types.find(binding.name.offset);
                        if (type != local_types.end()) index_member(type->second, tokens[j + 2].span);
                    }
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
                                index_member(param.type, tokens[j + 2].span);
                    }
                    continue;
                }
                // Before instantiation there is no bound constant for Enum.member.
                // Only resolve the path after ruling out local and parameter receivers.
                auto last = j;
                while (last + 2 < tokens.size() && tokens[last + 1].kind == token_kind::dot && tokens[last + 2].kind == token_kind::identifier)
                    last += 2;
                if (last == j) continue;
                const auto type_name = tokens[last - 2].span;
                const auto qualifier = path_name(text.substr(span.offset, end_of(type_name) - span.offset));
                index_enum_member(index, qualifier, type_name, tokens[last].span);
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

    void analysis::index_selections(std::size_t index) const {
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
                if (!pattern.value_parameter) {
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
            // Implicit dereference and user conversions move the written
            // expression below a synthesized call with the same source span.
            if (std::holds_alternative<name_expression>(syntax.value)) {
                if (const auto id = unit.binding_for({j}); id && syntax.span.text(text) == context[*id].name && !hidden_local(*id)) {
                    const auto target = source_binding(*id);
                    const auto offset = context[target].name_span.offset;
                    if (target.file_index == index && offset == syntax.span.offset) continue;
                    if (target.file_index == index && file.locals.contains(offset)) add(syntax.span, binding_name{index, offset});
                    else add(syntax.span, target);
                }
                continue;
            }
            if (const auto* call = std::get_if<call_expression>(&syntax.value)) {
                if (call->invoke_value || call->assemble_fields) continue;
                if (call->is_range_argument() || (call->iteration_call && call->name.text(text) == "for")) continue;
                if (const auto id = unit.symbol_for({j}); id && std::holds_alternative<function_symbol>(context[*id].value)) {
                    const auto op = context.function_syntax(*id).overloaded_operator;
                    if (op != token_kind::bad_token) {
                        add(operator_site(op, *call, tree, text), *id);
                        continue;
                    }
                }
                if (call->arguments.size() == 1) {
                    const auto source = tree[call->arguments.front()].span;
                    if (source.offset == call->name.offset && source.length == call->name.length) continue;
                }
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
                            const auto signature = context.declarations.callable_type(binding_type(*target));
                            if (signature != type_symbol::error) file.parameter_types[offset].insert(signature);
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
            source_span member{};
            if (const auto* access = std::get_if<qualified_name_expression>(&syntax.value)) member = access->member;
            if (const auto* op = std::get_if<unary_expression>(&syntax.value)) {
                if (op->case_projection) {
                    if (context.declarations.is_variant(bound->type)) add(op->operator_span, bound->type);
                    continue;
                }
                if (op->binding_arity) continue;
                member = op->operator_span;
            }
            // A projection of a variant uses its tag as an operation index.
            // Only written field names can identify a declaration for rename.
            if (member.length) {
                if (auto field = find_field(receiver, member.text(text))) {
                    // A synthesized initializer uses the declaration's name
                    // as its target. Keep the source declaration in the index.
                    const auto& record = std::get<native_type_declaration>(definition(field->owner).value);
                    if (field->owner.file_index == index && field->declaration(record).name.offset == member.offset) continue;
                    add(member, *field);
                }
            }
        }
        for (auto& [offset, site] : sites) file.names.push_back(std::move(site));
    }

    json::object analysis::selected_location(const name_target& target) const {
        if (const auto* id = std::get_if<symbol_id>(&target)) return location(id->file_index, context[*id].name_span);
        if (const auto* field = std::get_if<field_name>(&target)) {
            const auto& record = std::get<native_type_declaration>(definition(field->owner).value);
            const auto& declaration = field->declaration(record);
            return location(field->owner.file_index, declaration.name.length ? declaration.name : declaration.type);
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
            if (binding.kind == binding_kind::concept_name || binding.kind == binding_kind::interface_name || binding.kind == binding_kind::alias) continue;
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

    const analysis::member_names& analysis::excluded_members(std::size_t index, type_symbol receiver, std::optional<std::size_t> scalar) const {
        const auto key = receiver_key(receiver, scalar);
        const auto [entry, inserted] = rejected_extensions.try_emplace(std::pair{index, key});
        auto& excluded = entry->second;
        if (!inserted || key.empty()) return excluded;

        // Only receiver-dependent templates need a probe. Ordinary methods
        // and concrete extensions go through normal lookup below.
        std::vector<symbol_id> candidates;
        std::set<std::string_view> modules;
        for (const auto id : extensions) {
            const auto& fn = context.function_syntax(id);
            const std::string_view source = *files[id.file_index].text;
            const auto owner = fn.owner.text(source);
            const bool record = key.contains('<') && owner.contains('<') &&
                short_name(std::string_view(key).substr(0, key.find('<'))) == short_name(owner.substr(0, owner.find('<')));
            if (!record && !std::ranges::any_of(fn.patterns, [&](const auto& pattern) { return !pattern.value_parameter && pattern.spelling.text(source) == owner; })) continue;
            candidates.push_back(id);
            modules.insert(context.files[id.file_index].scope.name);
        }
        // Probe receiver-dependent free functions before offering their
        // namespace as an import, just as for an already visible call.
        const auto& scope = context.files[index].scope;
        for (const auto id : dot_templates) {
            const auto& fn = context.function_syntax(id);
            const auto& owner = context.files[id.file_index].scope.name;
            if (owner.empty() && !scope.name.empty()) continue;
            if (fn.contracts.file_private && id.file_index != index) continue;
            if (match_dot_receiver(id, {receiver, scalar}) != receiver_match::generic) continue;
            candidates.push_back(id);
            modules.insert(owner);
        }
        if (candidates.empty()) return excluded;
        if (scalar) modules.insert(context.files[context.declarations.scalars[*scalar].file_index].scope.name);
        // The written callback signature belongs to the receiver's file,
        // which need not declare any of the candidate functions.
        if (is_function_pointer(receiver)) modules.insert(scope.name);
        const bool record = !scalar && (is_struct_type(receiver) || is_class_type(receiver));
        const bool pointer = is_pointer(receiver);
        while (is_pointer(receiver)) receiver = pointee(receiver);
        if (is_struct_type(receiver) || is_class_type(receiver))
            modules.insert(context.files[context.declarations.native_definition(receiver).file_index].scope.name);
        if (is_enum_type(receiver)) modules.insert(context.files[context.declarations.definition(receiver).file_index].scope.name);

        // The private compiler can share the provider modules and their
        // imports across every receiver that needs this same set of sources.
        std::set<std::size_t> selected;
        auto select_providers = [&] {
            for (bool changed = true; changed;) {
                changed = false;
                for (std::size_t i = 0; i < files.size(); ++i) {
                    const auto& scope = context.files[i].scope;
                    if (!modules.contains(scope.name) || !selected.insert(i).second) continue;
                    for (const auto& name : scope.imports) changed |= modules.insert(name).second;
                }
            }
        };
        select_providers();
        // A named receiver can use the same proof during a preview when
        // every candidate and its dependencies still match the bundle.
        if (!scalar && !selected.empty() && std::ranges::all_of(selected, [&](std::size_t i) {
                return files[i].signatures.target && !files[i].signatures.exclusions.empty() && !context.files[i].scope.name.empty();
            })) {
            const auto& index = files[*selected.begin()].signatures;
            const auto rows = std::ranges::equal_range(index.exclusions, key, {}, &library_exclusion::receiver);
            const auto target = record || pointer ? index.record_target : index.target;
            bool covered = false;
            for (const auto& row : rows) {
                if (!(row.targets & target)) continue;
                covered = true;
                for (const auto& name : row.functions) excluded.emplace(name);
            }
            if (covered) return excluded;
        }
        // Only a live probe benefits from including the caller to share a
        // session across concrete records from different imports. Template
        // arguments must still be resolved in their original provider scope.
        if (record && !key.contains('<') && !scope.name.empty() && modules.insert(scope.name).second) select_providers();
        // Each probe owns a compiler session for the entire import closure.
        // Keep the answers per receiver, but only one scratch session alive.
        // Each receiver can specialize many generic functions. Bound the
        // speculative registry before its instance budget can change which
        // methods a later receiver appears to support.
        constexpr std::size_t receiver_limit = 4;
        if (!probe || probe->sources != selected || (probe->receivers.size() >= receiver_limit && !probe->receivers.contains(key))) {
            probe.reset();
            auto next = std::make_unique<member_probe>();
            std::vector<mamba::extension_probe::source> sources;
            sources.reserve(selected.size());
            next->buffers.reserve(selected.size());
            for (const auto i : selected) {
                const auto& input = files[i];
                const auto& syntax = context.files[i].syntax;
                const bool indexed = input.dependency && input.index_only && !syntax.tree.nodes.empty() && !syntax.has_errors();
                next->buffers.push_back(input.text);
                sources.push_back({*input.text, indexed ? &syntax : nullptr});
            }
            next->sources = std::move(selected);
            next->compiler = std::make_unique<mamba::extension_probe>(sources);
            probe = std::move(next);
        }
        probe->receivers.insert(key);
        for (const auto id : candidates) {
            const auto& name = context[id].name;
            if (probe->compiler->rejects(name, key)) excluded.insert(name);
        }
        return excluded;
    }

    std::optional<json::array> analysis::suggest_fields(std::size_t index, std::string_view before_word, const bound_expression& literal, bool safe_context, const completion_scope* peers, bool& resolved, const unbound_members* missing) const {
        const auto dot = before_word.find_last_not_of(" \r\n\t");
        if (dot == before_word.npos || before_word[dot] != '.') return {};
        const bool safe_dot = dot && before_word[dot - 1] == '?';
        const auto last = before_word.substr(0, dot - safe_dot).find_last_not_of(" \r\n\t");
        if (last == before_word.npos) return {};
        const auto& file = files[index];
        const auto& unit = context.files[index];
        const auto* receiver = literal.type == type_symbol::error ? file.name_at(last) : nullptr;
        if (auto kind = reflection_at(index, last + 1)) {
            json::array items;
            const auto sequence = file.reflection_sequences.find(last + 1);
            const bool imported = unit.scope.name == library_roles::iteration_action_space || std::ranges::contains(unit.scope.imports, library_roles::iteration_action_space);
            for (const auto& member : reflection_members(*kind)) {
                json::object item{{"label", member.name}, {"kind", member.method() ? 2 : 10}, {"detail", member.reflection_signature(context.declarations)},
                    {"documentation", instructions.localized(member.description)}};
                if (member.name == "iterator" && sequence != file.reflection_sequences.end()) {
                    item["detail"] = "iterator(): iterator<" + context.declarations.spelling(element_type(sequence->second)) + ">";
                    if (!imported) import_point(index).attach(item, library_roles::iteration_action_space);
                }
                items.push_back(std::move(item));
            }
            if (sequence != file.reflection_sequences.end()) {
                const auto declared = items.size();
                append_interface_methods(items, index, {sequence->second, {}, receiver_storage::read_only, {}, safe_context, caller_at(index, dot)});
                if (items.size() == declared) {
                    const auto insertion = import_point(index);
                    for (const auto& [name, signature] : iterable_defaults()) {
                        json::object item{{"label", name}, {"kind", 2}, {"detail", signature}};
                        if (!imported) insertion.attach(item, library_roles::iteration_action_space);
                        items.push_back(std::move(item));
                    }
                }
            }
            resolved = true;
            return items;
        }
        const auto caller = caller_at(index, dot);
        auto complete_type = [&](type_symbol type) {
            return member_completions(index, {type, {}, receiver_storage::unknown, {}, safe_context, caller});
        };
        receiver_argument argument{literal.type, {}, receiver_storage::temporary, literal.constant};
        auto& type = argument.type;
        bool pack = false;
        if (receiver) {
            if (auto* local = std::get_if<binding_name>(&receiver->target)) pack = files[local->file_index].locals.at(local->offset).pack;
            if (auto* field = std::get_if<field_name>(&receiver->target); field && field->receiver != type_symbol::error) {
                type = binding_type(*field);
                argument.storage = receiver_storage::unknown;
            }
            if (auto* id = std::get_if<symbol_id>(&receiver->target)) {
                const auto& symbol = context[*id];
                argument = symbol_receiver(context.files[id->file_index], symbol);
                if (auto* param = std::get_if<parameter_symbol>(&symbol.value)) {
                    const auto& fn = context.function_syntax(param->function);
                    pack = !fn.parameters.empty() && fn.parameters.back().pack && fn.parameters.back().name.offset == symbol.name_span.offset;
                }
            }
        }
        if (missing && type == type_symbol::error && receiver && !pack) return {};
        if (receiver && !pack && type == type_symbol::error) {
            std::optional<std::size_t> owner;
            if (const auto* id = std::get_if<symbol_id>(&receiver->target); id && id->file_index == index)
                owner = context[*id].name_span.offset;
            if (const auto* local = std::get_if<binding_name>(&receiver->target); local && local->file_index == index) owner = local->offset;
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
                auto common = complete_type(*types.begin());
                for (auto it = std::next(types.begin()); it != types.end(); ++it)
                    intersect(common, complete_type(*it));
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
                    if (local && local->name.offset == *owner) {
                        annotation = local_type(context, unit, *local, *file.text);
                        break;
                    }
                }
            }
            if (annotation) {
                const auto path = path_name(annotation->text(*file.text));
                bool ambiguous = false;
                const auto concrete = context.declarations.resolve(unit.scope, path, ambiguous);
                if (concrete != type_symbol::error) return complete_type(concrete);
                if (const auto it = unit.record_annotations.find(path); it != unit.record_annotations.end())
                    return complete_type(it->second);
                const auto open = path.find('<');
                if (open != path.npos) {
                    auto base = unit.scope.lookup(record_templates, path.substr(0, open), ambiguous);
                    if (ambiguous || base == record_templates.end()) return {};
                    std::optional<json::array> common;
                    for (std::size_t i = 0; i < files.size(); ++i) {
                        for (const auto& [node, info] : context.files[i].template_definitions) {
                            if (info.primary != base->second) continue;
                            const auto& record = std::get<native_type_declaration>(definition({ i, node }).value);
                            json::array candidates;
                            const auto access = access_scope(index, caller);
                            visit_record_methods(context.files[i], record.name, access, [&](symbol_id id, const function_declaration& method, node_id declaration) {
                                if (safe_context && requires_unsafe_call(id)) return;
                                json::object item{ { "label", method.name.text(*files[i].text) }, { "kind", 2 }, { "detail", template_header({i, declaration.index}) } };
                                attach_function_documentation(item, id);
                                candidates.push_back(std::move(item));
                            });
                            if (record.fields) for (const auto& field : *record.fields) {
                                if (!access.allows(field.visibility, i, record.name, field.friends)) continue;
                                const auto source = std::string_view(*files[i].text);
                                candidates.push_back(json::object{ { "label", field.name.text(source) }, { "kind", 5 },
                                    { "detail", path_name(field.type.text(source)) } });
                            }
                            if (common) intersect(*common, candidates);
                            else common = std::move(candidates);
                        }
                    }
                    if (common) resolved = true;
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
        if (type == type_symbol::error || before_word[last] == ')' || argument.storage == receiver_storage::unknown) {
            const auto& tree = unit.syntax.tree;
            for (std::size_t j = 0; j < tree.root.index; ++j) {
                const auto& node = tree.nodes[j];
                if (end_of(node.span) != last + 1) continue;
                // The trailing block and its call end at the same brace. Inline
                // iteration lowers the block to the element declaration (it).
                // Neither argument is the receiver, even in a snapshot from
                // before the dot was typed.
                if (std::holds_alternative<variable_declaration>(node.value)) continue;
                if (std::holds_alternative<lambda_expression>(node.value)) {
                    const auto* call = std::get_if<call_expression>(&tree.nodes[j + 1].value);
                    if (call && call->trailing_lambda && !call->arguments.empty() && call->arguments.back().index == j) continue;
                }
                if (const auto* bound = unit.expression_for({ j }); bound && bound->type != type_symbol::error) {
                    // Postorder puts the operand of a postfix dot before
                    // any surrounding unary or binary expression.
                    argument = {bound->type, bound->scalar, completion_storage(unit, {j}), bound->constant};
                    break;
                }
            }
        }
        if (type != type_symbol::error) {
            argument.safe_context = safe_context;
            argument.caller = caller;
            if (safe_dot && is_optional(type)) type = element_type(type);
            if (missing && !covers_receiver(*missing, argument)) return {};
            const auto key = member_cache_key(argument);
            resolved = peers ? !key.type.empty() && peers->members.contains(key) : !key.type.empty() || (missing && library_receiver_type(type));
            return member_completions(index, argument, peers, missing);
        }
        if (before_word[last] == ')' || before_word[last] == ']') return json::array{};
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
            if (offset && !field->property && !field->mapped && field->ordinal < layout.offsets.size()) *offset += layout.offsets[field->ordinal];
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

    // Before a closing '>' the parser may see a comparison instead of
    // a method call. Use the receiver type from this document revision.
    std::vector<compilation_unit_result::member_template> analysis::method_templates_at(std::size_t index, source_span receiver, source_span member) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        const auto* hit = files[index].name_at(receiver.offset);
        auto type = hit ? binding_type(hit->target) : type_symbol::error;
        if (type == type_symbol::error) {
            for (std::size_t i = 0; i < tree.root.index; ++i) {
                if (end_of(tree.nodes[i].span) != end_of(receiver)) continue;
                if (const auto* expression = unit.expression_for({ i }); expression && expression->type != type_symbol::error)
                    type = expression->type;
            }
        }
        type = optional_base(type);
        if (type == type_symbol::error) return {};
        const auto name = member.text(*files[index].text);
        const auto access = access_scope(index, caller_at(index, member.offset));
        std::vector<compilation_unit_result::member_template> result;
        auto append = [&](symbol_id id) {
            const auto& fn = context.function_syntax(id);
            if (fn.method_template() && fn.has_receiver() && access.allows(id, type))
                result.push_back(bind_method_template(id, type));
        };
        if (const auto groups = context.method_templates.find(type); groups != context.method_templates.end()) {
            if (const auto methods = groups->second.find(name); methods != groups->second.end())
                for (const auto id : methods->second) append(id);
        } else if (is_native_type(type)) {
            const auto direct = context.functions.find(method_key(context.declarations.native_definition(type).name, name));
            if (direct != context.functions.end()) {
                const auto overloads = context.function_overloads(direct->second);
                if (overloads.empty()) append(direct->second);
                else for (const auto id : overloads) append(id);
            }
        }
        if (const auto defaults = unit.interface_methods.find(type); defaults != unit.interface_methods.end()) {
            for (const auto& candidate : defaults->second) {
                const auto& fn = context.function_syntax(candidate.id);
                if (fn.method_template() && fn.name.text(*files[candidate.id.file_index].text) == name && access.allows(candidate.id, type))
                    result.push_back(candidate);
            }
        }
        return result;
    }

    std::optional<symbol_id> analysis::unique_importable_function(std::size_t index, std::string_view name) const {
        const auto& scope = context.files[index].scope;
        std::optional<symbol_id> candidate;
        for (const auto& [path, id] : context.functions) {
            if (!path.ends_with(name) || short_name(path) != name || id.file_index == index) continue;
            const auto& space = context.files[id.file_index].scope.name;
            if (space.empty() || space == scope.name || std::ranges::contains(scope.imports, space)) continue;
            if (is_header(files[id.file_index].uri)) continue;
            const auto& fn = context.function_syntax(id);
            if (fn.owner.length || fn.contracts.file_private || fn.is_lambda || fn.template_origin || path != qualify(space, name)) continue;
            if (candidate) return {};
            candidate = id;
        }
        return candidate;
    }

    std::optional<analysis::argument_list> analysis::arguments_at(std::size_t index, std::size_t byte, bool inside_initializer, std::string_view* unresolved_name) const {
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
            bool initializer = false;
            std::string_view unresolved{};
        };
        std::vector<level> stack;
        std::optional<argument_list> closed;
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            const auto& token = tokens[i];
            const auto kind = token.kind;
            if (kind == unterminated_character || kind == unterminated_string) return {};
            if (kind == open_parenthesis || kind == open_bracket) {
                const auto* hit = files[index].name_at(token.span.offset);
                const auto* id = hit && !hit->declaration && hit->span.offset == token.span.offset ? std::get_if<symbol_id>(&hit->target) : nullptr;
                if (id && std::holds_alternative<function_symbol>(context[*id].value)) {
                    const auto op = context.function_syntax(*id).overloaded_operator;
                    if (op == call_operator || op == index_get || op == index_set) {
                        stack.push_back({kind == open_bracket ? close_bracket : close_parenthesis,
                            argument_list{context.function_source(*id), 0, false, token.span.offset}});
                        continue;
                    }
                }
            }
            if (kind == less || kind == open_parenthesis) {
                std::optional<argument_list> list;
                std::string_view unresolved;
                // Both optional imports and function values use f?.(args).
                const bool optional = kind == open_parenthesis && i >= 3 && tokens[i - 1].kind == dot && tokens[i - 2].kind == question;
                const auto before = optional ? i - 2 : i;
                auto callable = [&](type_symbol type) {
                    if (optional && is_optional(type)) type = element_type(type);
                    return is_optional(type) ? type : context.declarations.callable_type(type);
                };
                if (kind == open_parenthesis && before && (tokens[before - 1].kind == close_parenthesis || tokens[before - 1].kind == close_bracket || tokens[before - 1].kind == close_brace)) {
                    // The callee can be an expression, as in factory()(value).
                    const auto end = end_of(tokens[before - 1].span);
                    for (std::size_t j = 0; j < tree.root.index; ++j) {
                        const auto span = tree.nodes[j].span;
                        if (end_of(span) != end) continue;
                        const auto* value = unit.expression_for({ j });
                        if (value && is_function_pointer(callable(value->type)))
                            list = argument_list{ {}, 0, false, span.offset, nullptr, callable(value->type), nullptr, node_id{ j } };
                    }
                } else if (kind == open_parenthesis && i && tokens[i - 1].kind == greater && closed) {
                    list = argument_list{ closed->source, 0, false, closed->name_offset };
                } else if (before && tokens[before - 1].kind == identifier &&
                           (kind != less || end_of(tokens[before - 1].span) == token.span.offset)) {
                    const auto id = tokens[before - 1].span;
                    auto start = before - 1;
                    while (start >= 2 && tokens[start - 1].kind == dot && tokens[start - 2].kind == identifier) start -= 2;
                    const auto offset = tokens[start].span.offset;
                    const auto path = path_name(text.substr(offset, end_of(id) - offset));
                    const auto* hit = files[index].name_at(id.offset);
                    if (!hit || !hit->declaration) {
                        auto callback = hit ? callable(binding_type(hit->target)) : type_symbol::error;
                        if (kind == open_parenthesis && is_optional(callback)) {
                            // The binder can prove a nullable local callable at
                            // this site without changing its declared type.
                            for (const auto& [node, indirect] : unit.indirect_calls) {
                                const auto* call = std::get_if<call_expression>(&tree.nodes[node].value);
                                if (call && call->name.offset == id.offset) {
                                    callback = indirect.type;
                                    break;
                                }
                            }
                        }
                        const auto* layout = hit ? std::get_if<layout_site>(&hit->target) : nullptr;
                        const auto* operation = layout ? layout->operation : !hit ? layout_operation(path) : nullptr;
                        if (kind == open_parenthesis && is_function_pointer(callback))
                            list = argument_list{ {}, 0, false, id.offset, nullptr, callback };
                        else if (kind == open_parenthesis && operation && operation->name != "union")
                            list = argument_list{ {}, 0, false, id.offset, nullptr, type_symbol::error, operation };
                        else if (kind == less && hit && std::holds_alternative<binding_name>(hit->target) &&
                            [&] {
                                const auto binding = std::get<binding_name>(hit->target);
                                const auto kind = files[binding.file_index].locals.at(binding.offset).kind;
                                return kind == binding_kind::concept_name || kind == binding_kind::interface_name || kind == binding_kind::alias;
                            }()) list = argument_list{ {}, 0, true, id.offset };
                        else {
                            auto source = lookup_template(index, path);
                            if (hit) {
                                if (const auto* type = std::get_if<type_symbol>(&hit->target); kind == open_parenthesis && type && is_native_type(*type)) {
                                    const auto& entry = context.declarations.native_definition(*type);
                                    if (!entry.object && !entry.closure_environment)
                                        source = template_source{entry.file_index, entry.node_index};
                                }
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
                                if (!ambiguous && fn != context.functions.end()) {
                                    source = context.function_source(fn->second);
                                } else if (!ambiguous) {
                                    const auto type = context.declarations.resolve(unit.scope, path, ambiguous);
                                    if (!ambiguous && is_native_type(type)) {
                                        const auto& record = context.declarations.native_definition(type);
                                        const auto factory = context.functions.find(method_key(record.name, constructor_name));
                                        if (factory != context.functions.end()) source = context.function_source(factory->second);
                                        else if (const auto defaults = context.find_function(method_key(record.name, field_defaults_name)))
                                            source = context.function_source(*defaults);
                                        else if (!record.object && !record.closure_environment && !record.is_union && !record.opaque_class)
                                            source = template_source{record.file_index, record.node_index};
                                    } else if (inside_initializer && !ambiguous && type == type_symbol::error && !hit &&
                                               start == i - 1 && (!start || tokens[start - 1].kind != dot))
                                        unresolved = id.text(text);
                                }
                            }
                            if (kind == less && before >= 3 && tokens[before - 2].kind == dot) {
                                auto prior = before - 3;
                                if (prior && tokens[prior].kind == question) --prior;
                                auto methods = method_templates_at(index, tokens[prior].span, id);
                                if (methods.empty()) {
                                    // A qualified static call has no value receiver.
                                    bool ambiguous = false;
                                    const auto fn = context.lookup_call(unit.scope, path, ambiguous);
                                    if (!ambiguous && fn != context.functions.end() && context.function_syntax(fn->second).is_static) {
                                        const auto access = access_scope(index, caller_at(index, id.offset));
                                        auto append = [&](symbol_id candidate) {
                                            if (!context.function_syntax(candidate).patterns.empty() && access.allows(candidate))
                                                methods.push_back({ candidate, {} });
                                        };
                                        const auto overloads = context.function_overloads(fn->second);
                                        if (overloads.empty()) append(fn->second);
                                        else for (const auto overload : overloads) append(overload);
                                    }
                                }
                                if (!methods.empty()) {
                                    list = argument_list{ context.function_source(methods.front().id), 0, true, id.offset };
                                    list->open_templates = std::move(methods);
                                }
                            }
                            if (!list && source) list = argument_list{ *source, 0, kind == less, id.offset };
                        }
                        if (kind == open_parenthesis && start == i - 1) {
                            const auto prefix = text.substr(0, id.offset);
                            const auto begin = prefix.find_last_of(";{}\r\n") + 1;
                            const bool statement = prefix.find_first_not_of(" \t", begin) == prefix.npos;
                            const auto gap = text.substr(end_of(id), token.span.offset - end_of(id));
                            const auto* bound = hit ? std::get_if<const assembly_opcode*>(&hit->target) : nullptr;
                            if (path == "is_literal" || path == "trustme" || path == "__assume" || path == "dibs" || path == "__exclusive" || path == "sayswho" || path == "proveit") {
                                list = argument_list{ {}, 0, false, id.offset };
                                list->query = find_instruction(path);
                            } else if (bound) list = argument_list{ {}, 0, false, id.offset, *bound };
                            else if (path == register_operand_name && !stack.empty() && stack.back().list &&
                                     stack.back().list->accepts_register()) {
                                list = argument_list{ {}, 0, false, id.offset };
                                list->register_position = stack.back().list->position;
                                list->register_mnemonic = stack.back().list->instruction->mnemonic;
                            }
                            else if (statement && !hit && !list && gap.find_first_of("\r\n") == gap.npos) {
                                // The parser has no instruction node until the closing parenthesis.
                                if (const auto* op = visible_instruction(context.files[index].scope, path))
                                    list = argument_list{ {}, 0, false, id.offset, op };
                            }
                        }
                    }
                }
                if (list) unresolved = {};
                if (!unresolved.empty()) list = argument_list{ {}, 0, false, tokens[i - 1].span.offset };
                if (kind == open_parenthesis || list) stack.push_back({ kind == less ? greater : close_parenthesis, list, false, unresolved });
            } else if (kind == open_bracket || kind == open_brace) {
                const auto previous = i ? tokens[i - 1].kind : bad_token;
                const bool initializer = kind == open_brace && (previous == open_parenthesis || previous == comma ||
                    previous == colon || previous == open_brace);
                stack.push_back({ kind == open_bracket ? close_bracket : close_brace, {}, initializer });
            } else if (kind == comma && !stack.empty() && stack.back().list) {
                auto& list = *stack.back().list;
                ++list.position;
                if (!list.argument_label.empty()) list.supplied_labels.push_back(list.argument_label);
                list.argument_label = {};
            } else if (kind == colon && i >= 2 && tokens[i - 1].kind == identifier &&
                       (tokens[i - 2].kind == open_parenthesis || tokens[i - 2].kind == comma) && !stack.empty() && stack.back().list) {
                auto& list = *stack.back().list;
                if ((!list.source && stack.back().unresolved.empty()) || list.template_arguments) continue;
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
        if (inside_initializer)
            while (!stack.empty() && stack.back().initializer) stack.pop_back();
        if (stack.empty()) return {};
        auto& current = stack.back();
        // Look up only the active call, after discarding completed calls.
        if (!current.unresolved.empty()) {
            if (unresolved_name) {
                *unresolved_name = current.unresolved;
                return {};
            }
            const auto target = unique_importable_function(index, current.unresolved);
            if (!target) return {};
            current.list->source = context.function_source(*target);
            current.list->needs_import = true;
        }
        return current.list;
    }

    analysis::template_argument_choices analysis::template_arguments_at(const argument_list& list) const {
        template_argument_choices choices;
        auto add = [&](template_source source) {
            const auto parameters = argument_patterns(definition(source));
            if (parameters.empty() || (list.position >= parameters.size() && !parameters.back().pack)) return;
            const auto& param = parameters[std::min(list.position, parameters.size() - 1)];
            if (!param.value_parameter) {
                choices.accepts_type = true;
                return;
            }
            const auto index = source.file_index;
            const auto name = path_name(param.annotation->text(*files[index].text));
            if (name.contains('<')) return;
            bool ambiguous = false;
            choices.value_types.insert(context.declarations.resolve(context.files[index].scope, name, ambiguous));
        };
        if (!list.open_templates.empty()) {
            for (const auto& method : list.open_templates) add(context.function_source(method.id));
        } else if (list.source) add(*list.source);
        return choices;
    }

    std::optional<analysis::member_preview::request> analysis::member_preview::parse(std::string_view text, const json::value& params) {
        using enum token_kind;
        const auto prefix = text_before_cursor(text, params);
        const auto last = prefix.find_last_not_of(identifier_characters);
        if (last == prefix.npos || prefix[last] != '.') return {};
        const auto start = prefix.find_last_of("\r\n") + 1;
        const auto tokens = parts(text, {start, prefix.size() - start});
        auto remaining = std::span(tokens);
        if (remaining.size() >= 3 && (remaining[0].kind == val_keyword || remaining[0].kind == var_keyword) &&
            remaining[1].kind == identifier && remaining[2].kind == equals) remaining = remaining.subspan(3);
        else if (!remaining.empty() && remaining.front().kind == return_keyword) remaining = remaining.subspan(1);
        // Calls such as println(await client.get_async(...)) leave the
        // receiver's scope unchanged. Never cross blocks or member chains.
        while (remaining.size() > 2) {
            if (remaining.front().span.text(text) == "await" || remaining.front().kind == open_parenthesis)
                remaining = remaining.subspan(1);
            else if (remaining.front().kind == identifier && remaining[1].kind == open_parenthesis)
                remaining = remaining.subspan(2);
            else break;
        }
        if (remaining.size() == 3 && remaining.back().kind == identifier) remaining = remaining.first(2);
        if (remaining.size() != 2 || remaining[0].kind != identifier || remaining[1].kind != dot || end_of(tokens.back().span) != prefix.size()) return {};
        return request{text, remaining.front().span.text(text), params.at("position").at("line").to_number<std::size_t>()};
    }

    void analysis::signature_preview::prepare(const analysis& snapshot, std::string_view uri, std::string_view text, const json::value& change) {
        const auto inserted = std::string_view(change.at("text").as_string());
        const bool name = !inserted.empty() && inserted.find_first_not_of(identifier_characters) == inserted.npos;
        const auto open = inserted.find('(');
        const bool call = open != inserted.npos && (inserted.substr(open) == "(" || inserted.substr(open) == "()") &&
            inserted.substr(0, open).find_first_not_of(identifier_characters) == inserted.npos;
        const bool delimiter = call || inserted == "," || inserted == ":";
        if (!name && !delimiter && inserted.find_first_not_of(" \t") != inserted.npos) return;
        const json::value params = json::object{{"position", change.at("range").at("start")}};
        const auto start = text_before_cursor(text, params).size();
        const auto cursor = start + (call ? open + 1 : inserted.size());
        if (cursor > text.size()) return;
        if (!delimiter && matches(text, cursor)) return;
        const auto before = text.substr(0, cursor);
        if (name) {
            // A following '(' can arrive while the last letter is still binding.
            // Only speculate on a visible function. edited_signature checks
            // scope, overloads and the unchanged text around the call.
            const auto word = before.substr(before.find_last_not_of(identifier_characters) + 1);
            const auto file = std::ranges::lower_bound(snapshot.files, uri, {}, &analysis::file::uri);
            if (word.empty() || file == snapshot.files.end() || file->uri != uri) return;
            const auto& scope = snapshot.context.files[file - snapshot.files.begin()].scope;
            bool ambiguous = false;
            const auto target = snapshot.context.lookup_call(scope, word, ambiguous);
            if ((!ambiguous && target != snapshot.context.functions.end()) || before.substr(0, cursor - word.size()).ends_with('.')) {
                std::string call(text);
                call.insert(cursor, "()");
                if (!snapshot.edited_signature(uri, call, cursor + 1, *this).is_null()) return;
            }
        }
        // An edit may start in an existing call. Capture its signature before
        // binding the argument so the next comma need not wait for that work.
        const auto last = before.find_last_of("(){};");
        if (last != before.npos && before[last] == '(')
            snapshot.edited_signature(uri, text, cursor, *this);
    }

    bool analysis::signature_preview::matches(std::string_view text, std::size_t cursor) const {
        if (signature.is_null() || cursor < prefix.size() || cursor > text.size() || !text.starts_with(prefix)) return false;
        // The first argument can change which overload is selected.
        if (cursor != prefix.size() && signature.at("signatures").as_array().size() != 1) return false;
        const auto rest = text.substr(cursor);
        return rest == suffix || (prefix.ends_with('(') && suffix.starts_with(')') && rest == std::string_view(suffix).substr(1));
    }

    json::value analysis::signature_preview::lookup(std::string_view text, std::size_t cursor) const {
        if (!matches(text, cursor)) return nullptr;
        if (!prefix.ends_with('(')) return cursor == prefix.size() ? signature : nullptr;
        // Positional arguments cannot change a unique, non-template
        // signature. Only count top-level commas in this exact call.
        const auto args = text.substr(prefix.size(), cursor - prefix.size());
        const auto tokens = parts(args, {0, args.size()});
        const auto end = tokens.empty() ? 0 : end_of(tokens.back().span);
        if (args.find_first_not_of(" \t\r\n", end) != args.npos) return nullptr;
        std::size_t position = 0;
        for (const auto& token : tokens) {
            using enum token_kind;
            switch (token.kind) {
                case comma: ++position; break;
                case open_parenthesis: case close_parenthesis: case open_brace: case close_brace:
                case open_bracket: case close_bracket: case less: case greater: case colon: case semicolon:
                case function_keyword: case bad_token: case unterminated_character: case unterminated_string: return nullptr;
                default: break;
            }
        }
        auto result = signature;
        auto& item = result.at("signatures").as_array().front();
        const auto count = item.at("parameters").as_array().size();
        const auto active = count ? std::min(position, count - 1) : 0;
        item.at("activeParameter") = active;
        result.at("activeParameter") = active;
        return result;
    }

    // Zero cannot start a call with a preceding identifier. The lexer keeps
    // punctuation in strings and comments out of the argument count.
    static std::size_t simple_call_open(std::span<const part> tokens) {
        using enum token_kind;
        auto open = tokens.size();
        while (open) {
            const auto kind = tokens[--open].kind;
            if (kind == open_parenthesis) break;
            if (kind == close_parenthesis || kind == open_brace || kind == close_brace || kind == open_bracket ||
                kind == close_bracket || kind == less || kind == greater || kind == semicolon || kind == function_keyword ||
                kind == unterminated_string || kind == unterminated_character) return 0;
        }
        return open && tokens[open - 1].kind == identifier ? open : 0;
    }

    json::value analysis::startup_signature(const documents& inputs, const std::string& uri, std::size_t cursor, signature_preview& preview, const language_pack& language, bool loading_headers) const {
        const auto current = inputs.find(uri);
        if (current == inputs.end() || uri.starts_with("jvav-stdlib:")) return nullptr;
        const auto& source = current->second;
        const auto& scope = source.index->scope;
        const std::string_view text = *source.text();
        if (cursor > text.size()) return nullptr;
        const auto tokens = parts(text, {0, cursor});
        const auto open = simple_call_open(tokens);
        if (!open) return nullptr;
        const bool qualified = open >= 2 && tokens[open - 2].kind == token_kind::dot;
        if (qualified && open < 3) return nullptr;
        auto root = open - (qualified ? 3 : 1);
        // A constructor followed by an instance call can use the same
        // provider as a static call. Leave longer chains to the full binder.
        const bool constructed = qualified && tokens[root].kind == token_kind::close_parenthesis;
        if (constructed) {
            unsigned depth = 1;
            while (root && depth) {
                const auto kind = tokens[--root].kind;
                if (kind == token_kind::close_parenthesis) ++depth;
                if (kind == token_kind::open_parenthesis) --depth;
            }
            if (!root || depth) return nullptr;
            --root;
        }
        if (tokens[root].kind != token_kind::identifier || (root && tokens[root - 1].kind == token_kind::dot)) return nullptr;
        const auto name = tokens[root].span.text(text);
        // A local or another declaration could hide the indexed name. The
        // full snapshot remains authoritative for overloads and shadowing.
        bool same_file = false;
        for (std::size_t i = 0; i < root; ++i) {
            if (tokens[i].kind != token_kind::identifier || tokens[i].span.text(text) != name) continue;
            if (!qualified && i && tokens[i - 1].kind == token_kind::function_keyword) same_file = true;
            else if (tokens[i + 1].kind != token_kind::open_parenthesis && (!qualified || tokens[i + 1].kind != token_kind::dot)) return nullptr;
        }

        if (loading_headers && (!same_file || scope.name == "C" || scope.name == "cpp" || scope.name == "objc")) return nullptr;
        auto provider = same_file ? current : inputs.end();
        bool imported = same_file, ambiguous = false;
        for (auto it = inputs.begin(); it != inputs.end(); ++it) {
            if (it == current) continue;
            const auto& file = it->second;
            const auto& space = file.index->scope.name;
            const bool visible = scope.name == space || std::ranges::contains(scope.imports, space);
            if ((qualified || imported) && !visible) continue;
            const auto& page = file.completions;
            if (!page.target) {
                if (!file.text()->contains(name)) continue;
                // A generated C extern block has no lexical export list.
                // Bind it with the caller and let normal lookup verify the hit.
                if (!file.index->preview_names) {
                    if (it->first != header_uri) return nullptr;
                } else {
                    const auto& names = *file.index->preview_names;
                    if (std::ranges::none_of(names, [&](source_span span) { return span.text(*file.text()) == name; })) continue;
                }
                if (!visible || imported) return nullptr;
                provider = it;
                imported = true;
                ambiguous = false;
                continue;
            }
            for (const auto& entry : page.named(name)) {
                if (!(entry.targets & page.target)) continue;
                if (visible && !imported) {
                    provider = inputs.end();
                    ambiguous = false;
                    imported = true;
                }
                const bool callable = qualified ? entry.kind == 7 || entry.kind == 22 : entry.kind == 3;
                if (!callable || entry.primitive || (provider != inputs.end() && (provider != it || !visible || qualified))) ambiguous = true;
                provider = it;
            }
        }
        if (ambiguous || provider == inputs.end()) return nullptr;
        // Bind the caller together with the selected declaration. Keep
        // overload selection, parameter docs and imports on the normal path.
        auto local = header_preview(language);
        documents files_to_bind{*current};
        if (provider != current) files_to_bind.insert(*provider);
        local->update(files_to_bind, uri, {}, {}, cursor);
        if (loading_headers) {
            // A local declaration takes precedence over imports. Its signature
            // must also be independent of foreign types and overloads.
            const auto& bound = local->context;
            if (bound.files.size() != 1) return nullptr;
            bool conflict = false;
            const auto fn = bound.lookup_call(bound.files.front().scope, name, conflict);
            if (conflict || fn == bound.functions.end() || !bound.function_overloads(fn->second).empty()) return nullptr;
            const auto& syntax = bound.function_syntax(fn->second);
            if (!syntax.return_type || lookup_type(syntax.return_type->text(text)) == type_symbol::error ||
                !syntax.patterns.empty() || syntax.owner.length) return nullptr;
            for (const auto& p : syntax.parameters)
                if (p.default_value || lookup_type(p.type.text(text)) == type_symbol::error) return nullptr;
            return local->edited_signature(uri, text, cursor, preview);
        }
        auto hint = local->edited_signature(uri, text, cursor, preview);
        if (!hint.is_null() || !imported) return hint;
        const auto index = static_cast<std::size_t>(std::ranges::find(local->files, uri, &file::uri) - local->files.begin());
        if (index == local->files.size() || !local->caller_at(index, tokens[root].span.offset)) return nullptr;
        const auto list = local->arguments_at(index, cursor, true);
        if (!list || !list->source || list->name_offset != tokens[open - 1].span.offset ||
            local->files[list->source->file_index].uri != provider->first) return nullptr;
        const auto* decl = std::get_if<function_declaration>(&local->definition(*list->source).value);
        if (!decl || (qualified && decl->is_static == constructed)) return nullptr;
        return local->signature_help(index, cursor, *list);
    }

    json::value analysis::edited_signature(std::string_view uri, std::string_view text, std::size_t cursor, signature_preview& preview) const {
        using enum token_kind;
        const auto prefix = text.substr(0, cursor);
        const auto file = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (file == files.end() || file->uri != uri) return nullptr;
        const auto index = static_cast<std::size_t>(file - files.begin());
        const std::string_view previous = *file->text;
        const auto tokens = parts(prefix, {0, prefix.size()});
        if (tokens.empty() || prefix.find_first_not_of(" \t\r\n", end_of(tokens.back().span)) != prefix.npos) return nullptr;

        const auto open = simple_call_open(tokens);
        if (!open) return nullptr;
        const auto name = tokens[open - 1].span;
        const auto offset = tokens[open].span.offset;
        if (!previous.starts_with(prefix.substr(0, name.offset)) || !caller_at(index, name.offset)) return nullptr;
        const auto* hit = file->name_at(name.offset);
        const bool qualified = open >= 2 && tokens[open - 2].kind == dot;
        // Rapid typing may have added the last few letters and '(' in
        // the same batch. An existing binding must still match exactly.
        const auto callee = prefix.substr(name.offset, offset - name.offset);
        const auto prior = previous.substr(name.offset);
        const auto matched = static_cast<std::size_t>(std::ranges::mismatch(callee, prior).in1 - callee.begin());
        if (matched != callee.size() && hit) return nullptr;
        const auto suffix = text.substr(prefix.size());
        const auto old = prior.substr(matched);
        if (old != suffix && !(suffix.starts_with(')') && old == suffix.substr(1))) {
            if (!old.starts_with('(') || !old.ends_with(suffix)) return nullptr;
            const auto replaced = old.substr(0, old.size() - suffix.size());
            if (replaced.find_first_of("){};\r\n") != replaced.npos) return nullptr;
        }

        std::optional<symbol_id> target;
        bool needs_import = false;
        if (hit) {
            if (hit->declaration || !hit->selections.empty() || hit->span.offset != name.offset || hit->span.length != name.length) return nullptr;
            const auto* id = std::get_if<symbol_id>(&hit->target);
            if (!id || !std::holds_alternative<function_symbol>(context[*id].value)) return nullptr;
            target = *id;
        } else if (qualified) {
            // Require a binding at the unchanged receiver. A local can
            // shadow a type with the same spelling.
            if (open < 3 || tokens[open - 3].kind != identifier || (open >= 4 && tokens[open - 4].kind == dot)) return nullptr;
            const auto receiver = tokens[open - 3].span;
            auto type = file->bound_type(receiver);
            const bool instance = !is_native_type(type);
            if (instance) {
                const auto* binding = file->name_at(receiver.offset);
                if (!binding || binding->declaration || !binding->selections.empty() || binding->span.length != receiver.length) return nullptr;
                type = binding_type(binding->target);
                if (!is_native_type(type)) return nullptr;
            }
            const auto& record = context.declarations.native_definition(type);
            const auto fn = context.functions.find(method_key(record.name, name.text(prefix)));
            if (fn == context.functions.end() || context.function_syntax(fn->second).is_static == instance ||
                !access_scope(index, caller_at(index, name.offset)).allows(fn->second)) return nullptr;
            target = fn->second;
        } else {
            bool ambiguous = false;
            const auto& scope = context.files[index].scope;
            const auto fn = context.lookup_call(scope, name.text(prefix), ambiguous);
            if (ambiguous) return nullptr;
            if (fn != context.functions.end()) target = fn->second;
            else {
                if (context.declarations.resolve(scope, name.text(prefix), ambiguous) != type_symbol::error || ambiguous) return nullptr;
                target = unique_importable_function(index, name.text(prefix));
                if (!target) return nullptr;
                needs_import = true;
            }
        }
        const auto ordinary = [&](symbol_id id) {
            return context.function_syntax(id).patterns.empty() && !context.files[id.file_index].function_arguments.contains(id.index);
        };
        if (!ordinary(*target)) return nullptr;
        // Before any arguments, the declared overload set is sufficient.
        // Never rank it using bindings from an older call.
        const auto overloads = context.function_overloads(*target);
        const bool opening = open + 1 == tokens.size();
        if (!overloads.empty() && (!qualified || hit || !opening || !std::ranges::all_of(overloads, ordinary))) return nullptr;
        argument_list list{context.function_source(*target), 0, false, name.offset};
        list.needs_import = needs_import;
        for (auto i = open + 1; i < tokens.size(); ++i) {
            if (tokens[i].kind == comma) {
                ++list.position;
                if (!list.argument_label.empty()) list.supplied_labels.push_back(list.argument_label);
                list.argument_label = {};
            } else if (tokens[i].kind == colon) {
                if (i < open + 2 || tokens[i - 1].kind != identifier || (i != open + 2 && tokens[i - 2].kind != comma)) return nullptr;
                list.argument_label = tokens[i - 1].span.text(prefix);
            }
        }
        auto result = signature_help(index, name.offset, list);
        if (!result.is_null() && (opening || result.at("signatures").as_array().size() == 1)) {
            // Named arguments require the original label mapping. Only a
            // positional call can reuse the signature across argument edits.
            const bool positional = list.argument_label.empty() && list.supplied_labels.empty();
            preview.prefix = prefix.substr(0, positional ? end_of(tokens[open].span) : cursor);
            preview.suffix = suffix;
            preview.signature = result;
        }
        return result;
    }

    json::value analysis::signature_help(std::size_t index, std::size_t byte) const {
        auto list = arguments_at(index, byte, true);
        if (!list) return nullptr;
        if (list->register_position || list->query) {
            const auto& entry = list->register_position ? register_of : *list->query;
            const auto parameter = list->register_position ? "name" :
                entry.label == "dibs" || entry.label == "__exclusive" ? "resource" :
                entry.label == "trustme" || entry.label == "__assume" ? "condition: bool" : "expression";
            json::array parameters{json::object{{"label", parameter}}};
            if (entry.label == "proveit") parameters.push_back(json::object{{"label", "message: string"}});
            json::object item{
                { "label", entry.name },
                { "parameters", std::move(parameters) },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.description(entry) } } }
            };
            return json::object{ { "signatures", json::array{ std::move(item) } },
                                 { "activeSignature", 0 }, { "activeParameter", entry.label == "proveit" && list->position ? 1 : 0 } };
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
                const auto& tree = context.files[local->file_index].syntax.tree;
                std::span<const template_pattern> arguments;
                for (const auto& decl : tree.concepts)
                    if (decl.name.offset == local->offset) arguments = decl.patterns;
                for (const auto& decl : tree.interfaces)
                    if (decl.name.offset == local->offset) arguments = decl.patterns;
                if (binding.kind == binding_kind::alias) {
                    for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                        const auto* alias = std::get_if<scalar_declaration>(&tree[node].value);
                        if (alias && alias->name.offset == local->offset) arguments = alias->patterns;
                    }
                }
                if (!arguments.empty()) {
                    json::array params;
                    for (const auto& p : arguments)
                        params.push_back(json::object{ { "label", pattern_label(p, *file.text) } });
                    const auto active = std::min(list->position, params.size() - 1);
                    json::object item{ { "label", binding.detail }, { "parameters", std::move(params) } };
                    return json::object{ { "signatures", json::array{ std::move(item) } },
                        { "activeSignature", 0 }, { "activeParameter", active } };
                }
            }
            return nullptr;
        }
        return signature_help(index, byte, *list);
    }

    json::value analysis::signature_help(std::size_t index, std::size_t byte, const argument_list& list) const {
        json::array signatures;
        std::optional<std::size_t> selected;
        for (const auto& entry : call_signatures(index, byte, list)) {
            if (preview && entry.label.contains("<error>")) return nullptr;
            if (!selected && entry.accepts_labels(list)) selected = signatures.size();
            json::array params;
            for (const auto& parameter : entry.parameters)
                params.push_back(json::object{ { "label", parameter.label } });
            json::object item{ { "label", entry.label }, { "parameters", std::move(params) }, { "activeParameter", entry.active } };
            attach_signature_documentation(item, entry.source, list.needs_import);
            signatures.push_back(std::move(item));
        }
        if (signatures.empty()) return nullptr;
        const auto active = selected.value_or(0);
        const auto parameter = signatures[active].at("activeParameter").to_number<std::size_t>();
        return json::object{ { "signatures", std::move(signatures) }, { "activeSignature", active }, { "activeParameter", parameter } };
    }

    bool analysis::call_signature::accepts_labels(const argument_list& list) const {
        if (list.template_arguments) return list.position < parameters.size() || (!parameters.empty() && parameters.back().label.ends_with("..."));
        if (list.supplied_labels.empty() && list.argument_label.empty()) return true;
        const auto positional = list.position - list.supplied_labels.size();
        if (positional >= parameters.size()) return false;
        const auto remaining = std::span(parameters).subspan(positional);
        auto accepts = [&](std::string_view name) { return std::ranges::contains(remaining, name, &parameter::name); };
        return (list.argument_label.empty() || accepts(list.argument_label)) && std::ranges::all_of(list.supplied_labels, accepts);
    }

    std::optional<analysis::call_signature> analysis::field_signature(template_source source, type_symbol type, const member_access_scope& access) const {
        const auto* instance = is_native_type(type) ? &context.declarations.native_definition(type) : nullptr;
        if (instance) source = { instance->file_index, instance->node_index };
        const auto* record = std::get_if<native_type_declaration>(&definition(source).value);
        if (!record || record->is_interface || record->abstract || record->is_union) return {};
        const std::string_view text = *files[source.file_index].text;
        call_signature result{ source, record->local_name(text), {}, 0 };
        if (instance) {
            const auto& args = context.files[instance->file_index].record_arguments;
            if (const auto it = args.find(type); it != args.end()) result.label = instance_name(record->local_name(text), it->second);
        }
        result.label += '(';
        for (std::size_t i = 0; record->fields && i < record->fields->size(); ++i) {
            const auto& field = record->fields->at(i);
            if (!access.allows(field.visibility, source.file_index, record->name, field.friends, type)) {
                // An inaccessible required field makes this constructor unusable.
                if (!field.initializer) return {};
                continue;
            }
            const auto name = field.name.text(text);
            std::string item;
            if (reference_field(field.access)) item = std::string(field_specifier(field.access)) + " ";
            if (field.name.length) item += std::string(name);
            if (instance && i < instance->fields.size() && instance->fields[i].second != type_symbol::error) {
                if (field.name.length) item += ": ";
                item += context.declarations.spelling(instance->fields[i].second);
            } else if (field.type.length) {
                if (field.name.length) item += ": ";
                item += field.type.text(text);
            }
            if (field.initializer) item += " = " + std::string(context.files[source.file_index].syntax.tree[*field.initializer].span.text(text));
            if (!result.parameters.empty()) result.label += ", ";
            result.label += item;
            result.parameters.push_back({ std::move(item), name, instance && i < instance->fields.size() ? instance->fields[i].second : type_symbol::error });
        }
        result.label += ')';
        return result;
    }

    std::vector<analysis::call_signature> analysis::call_signatures(std::size_t index, std::size_t byte, const argument_list& list) const {
        if (!list.source) return {};
        const auto* hit = files[index].name_at(list.name_offset);
        const auto& unit = context.files[index];
        const call_expression* dot_call = nullptr;
        std::span<const compilation_unit_result::member_template> defaults;
        auto receiver_type = type_symbol::error;
        for (const auto& syntax : unit.syntax.tree.nodes) {
            const auto* call = std::get_if<call_expression>(&syntax.value);
            if (!call || !call->method || call->name.offset != list.name_offset || call->arguments.empty()) continue;
            dot_call = call;
            if (const auto* receiver = unit.expression_for(call->arguments.front())) {
                receiver_type = receiver->type;
                const auto it = unit.interface_methods.find(receiver_type);
                if (it != unit.interface_methods.end()) defaults = it->second;
            }
            break;
        }
        std::vector<call_signature> signatures;
        const auto access = access_scope(index, caller_at(index, byte));
        auto append = [&](const name_target* selected) {
            const auto* selected_id = selected ? std::get_if<symbol_id>(selected) : nullptr;
            const auto source = selected_id && std::holds_alternative<function_symbol>(context[*selected_id].value)
                ? context.function_source(*selected_id)
                : selected ? template_origin(*selected).value_or(*list.source) : *list.source;
            const auto& node = definition(source);
            const std::string_view text = *files[source.file_index].text;
            std::optional<compilation_unit_result::member_template> method;
            if (selected_id && !list.open_templates.empty()) {
                const auto it = std::ranges::find(list.open_templates, *selected_id, &compilation_unit_result::member_template::id);
                if (it != list.open_templates.end()) method = *it;
            } else if (dot_call) {
                if (const auto* fn = std::get_if<function_declaration>(&node.value); fn && fn->interface_default) {
                    const auto found = std::ranges::find_if(defaults, [&](const auto& m) { return context.function_source(m.id) == source; });
                    if (found != defaults.end()) method = *found;
                } else if (fn && fn->method_template()) {
                    if (const auto id = context.files[source.file_index].symbol_for({ source.node_index }))
                        method = bind_method_template(*id, receiver_type);
                }
            }
            auto label = method ? method_template_header(*method) : template_header(source);
            if (const auto* fn = std::get_if<function_declaration>(&node.value); fn && fn->is_static &&
                fn->constructor == constructor_kind::none && fn->overloaded_operator == token_kind::bad_token) {
                // At a static call the enclosing type arguments precede the
                // method arguments. Leave the declaration itself unchanged.
                std::string prefix;
                for (const auto& p : fn->patterns) {
                    if (p.spelling.offset >= fn->name.offset) break;
                    if (!prefix.empty()) prefix += ", ";
                    prefix += pattern_label(p, text);
                }
                if (!prefix.empty()) {
                    const auto at = end_of(fn->name) - node.span.offset;
                    if (at < label.size() && label[at] == '<') label.insert(at + 1, prefix + ", ");
                    else if (at <= label.size()) label.insert(at, "<" + prefix + ">");
                }
            }
            auto position = list.position;
            std::vector<call_signature::parameter> params;
            auto add = [&](std::string parameter, std::string_view name = {}) {
                params.push_back({ std::move(parameter), name });
            };
            if (list.template_arguments) {
                for (const auto& param : argument_patterns(node)) {
                    if (param.implicit) {
                        const auto& parameters = std::get<function_declaration>(node.value).parameters;
                        const auto it = std::ranges::find_if(parameters, [&](const auto& p) { return p.name.offset == param.spelling.offset; });
                        if (it != parameters.end()) add(std::string(it->name.text(text)));
                        continue;
                    }
                    if (std::holds_alternative<function_declaration>(node.value)) {
                        const auto end = end_of(param.annotation.value_or(param.spelling));
                        auto item = std::string(param.value_parameter ? "val " : "");
                        item += text.substr(param.spelling.offset, end - param.spelling.offset);
                        if (param.pack) item += "...";
                        add(std::move(item));
                    } else add(pattern_label(param, text));
                }
            } else if (const auto* fn = std::get_if<function_declaration>(&node.value)) {
                const bool free_receiver = dot_call && !fn->owner.length && !fn->parameters.empty();
                const bool operation = fn->overloaded_operator != token_kind::bad_token;
                const std::size_t first = fn->has_receiver() || free_receiver || (operation && !fn->parameters.empty());
                const auto id = selected_id ? std::optional{ *selected_id } : context.files[source.file_index].symbol_for({ source.node_index });
                if (dot_call && id && !fn->owner.length && !context.function_overloads(*id).empty()) {
                    const auto* receiver = context.files[index].expression_for(dot_call->arguments.front());
                    if (receiver && receiver->type != type_symbol::error && match_dot_receiver(*id, {receiver->type, receiver->scalar, receiver_storage::unknown, receiver->constant}) == receiver_match::none) return;
                }
                if (id && fn->owner.length && !access.allows(*id)) return;
                const bool reference = fn->result_reference != borrow_kind::none || std::ranges::any_of(fn->parameters, &parameter::reference);
                if (id && (fn->constructor == constructor_kind::field_defaults || fn->constructor == constructor_kind::inherited_fields)) {
                    const auto type = std::get<function_symbol>(context[*id].value).return_type;
                    auto fields = field_signature(source, type, access);
                    if (!fields) return;
                    label = std::move(fields->label);
                    params = std::move(fields->parameters);
                } else if (id && (fn->constructor != constructor_kind::none || (fn->patterns.empty() && (reference || operation || fn->owner.length || !context.function_overloads(*id).empty())))) {
                    label = signature(*id, signature_format::declaration);
                    const auto& parameters = std::get<function_symbol>(context[*id].value).parameters;
                    for (auto parameter : std::span(parameters).subspan(std::min(first, parameters.size())))
                        add(signature(parameter), context[parameter].name);
                } else if (id && context.files[id->file_index].function_arguments.contains(id->index)) {
                    const auto info = context.files[source.file_index].template_definitions.find(source.node_index);
                    if (info == context.files[source.file_index].template_definitions.end() || !info->second.constrained)
                        label = signature(*id);
                    const auto& parameters = std::get<function_symbol>(context[*id].value).parameters;
                    for (auto parameter : std::span(parameters).subspan(std::min(first, parameters.size())))
                        add(signature(parameter), context[parameter].name);
                } else {
                    for (const auto& param : std::span(fn->parameters).subspan(first)) {
                        if (!param.name.length) continue;
                        std::string item;
                        if (param.reference) item = param.borrow == borrow_kind::mut ? "mut ref " : "ref ";
                        if (param.move_parameter) item += "move ";
                        if (param.deferred) item += "defer ";
                        if (param.inferred_type) {
                            item += param.name.text(text);
                            add(std::move(item), param.name.text(text));
                            continue;
                        }
                        const auto end = param.default_value ? context.files[source.file_index].syntax.tree[*param.default_value].span : param.type;
                        const source_span span{ param.name.offset, end_of(end) - param.name.offset };
                        if (!method) item += span.text(text);
                        else item += method_template_header(*method, span);
                        if (param.pack) item += "...";
                        add(std::move(item), param.name.text(text));
                    }
                }
                if (id && fn->constructor != constructor_kind::field_defaults && fn->constructor != constructor_kind::inherited_fields) {
                    const auto& parameters = std::get<function_symbol>(context[*id].value).parameters;
                    for (std::size_t i = 0; i < params.size() && first + i < parameters.size(); ++i)
                        params[i].type = std::get<parameter_symbol>(context[parameters[first + i]].value).type;
                }
                if (free_receiver && id) label = signature(*id, signature_format::dot_call);
            } else {
                const auto* type = selected ? std::get_if<type_symbol>(selected) : nullptr;
                auto fields = field_signature(source, type ? *type : type_symbol::error, access);
                if (!fields) return;
                label = std::move(fields->label);
                params = std::move(fields->parameters);
            }
            if (!list.argument_label.empty()) {
                const auto it = std::ranges::find(params, list.argument_label, &call_signature::parameter::name);
                if (it != params.end()) position = it - params.begin();
            }
            if (list.argument_label.empty() && !list.supplied_labels.empty()) {
                position = list.position - list.supplied_labels.size();
                while (position < params.size() && std::ranges::contains(list.supplied_labels, params[position].name)) ++position;
            }
            const auto active = params.empty() ? 0 : std::min(position, params.size() - 1);
            if (!std::ranges::contains(signatures, label, &call_signature::label))
                signatures.push_back({ source, std::move(label), std::move(params), active });
        };
        if (!list.open_templates.empty()) {
            for (const auto& method : list.open_templates) {
                const name_target candidate = method.id;
                append(&candidate);
            }
        } else if (list.template_arguments) append(nullptr);
        else if (hit && !hit->selections.empty()) {
            for (const auto& selection : hit->selections) append(&selection);
        } else {
            append(hit ? &hit->target : nullptr);
            if (const auto primary = context.files[list.source->file_index].symbol_for({ list.source->node_index })) {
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
                if (dot_call) {
                    const auto name = dot_call->name.text(*files[index].text);
                    auto append_method = [&](symbol_id method) {
                        if (context.function_syntax(method).name.text(*files[method.file_index].text) != name) return;
                        const name_target candidate = method;
                        append(&candidate);
                    };
                    for (const auto& method : defaults) append_method(method.id);
                    for (const auto* table : { &context.methods, &context.method_templates }) {
                        const auto groups = table->find(receiver_type);
                        if (groups == table->end()) continue;
                        const auto overloads = groups->second.find(name);
                        if (overloads == groups->second.end()) continue;
                        for (const auto method : overloads->second) append_method(method);
                    }
                }
                // An unfinished argument list may not have a selected instance yet.
                for (std::size_t i = 0; i < files.size(); ++i) {
                    for (const auto& [node, info] : context.files[i].template_definitions) {
                        const template_source source{ i, node };
                        if (source == *list.source) continue;
                        if (info.primary != *list.source) {
                            const auto* fn = std::get_if<function_declaration>(&definition(source).value);
                            const auto* base = std::get_if<function_declaration>(&definition(*list.source).value);
                            if (!fn || !base || info.primary != source) continue;
                            const auto id = context.files[i].symbol_for({ node });
                            const auto other = context.files[list.source->file_index].symbol_for({ list.source->node_index });
                            if (!id || !other || context[*id].name != context[*other].name) continue;
                        }
                        const name_target candidate = source;
                        append(&candidate);
                    }
                }
            }
        }
        for (auto& signature : signatures) {
            signature.label = hover_type_names(std::move(signature.label));
            for (auto& parameter : signature.parameters)
                parameter.label = hover_type_names(std::move(parameter.label));
        }
        return signatures;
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
            if (const auto* number = std::get_if<float>(&constant)) return floating_literal(*number);
            if (const auto* number = std::get_if<double>(&constant)) return floating_literal(*number);
            if (const auto* str = std::get_if<constant_string>(&constant)) {
                if (type != type_symbol::string) return decls.spelling(type) + "(" + std::to_string((*str)->size() / stride(text_unit(type))) + " units)";
                return json::serialize(json::value(**str));
            }
            if (const auto* address = std::get_if<static_address>(&constant)) {
                if (!address->file) return "null";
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

    // Mamba specializes a method with the receiver arguments first. Only the
    // remaining arguments can be written after the method name at a call site.
    std::span<const template_argument> analysis::call_template_arguments(symbol_id id) const {
        const auto& unit = context.files[id.file_index];
        const auto found = unit.function_arguments.find(id.index);
        if (found == unit.function_arguments.end()) return {};
        const auto& fn = context.function_syntax(id);
        const std::span<const template_argument> all = found->second;
        if (!fn.owner.length || fn.is_static || fn.extension || fn.interface_default || fn.constructor != constructor_kind::none || !fn.template_origin) return all;
        const auto& original = std::get<function_declaration>(unit.syntax.tree[*fn.template_origin].value);
        const auto first = std::ranges::find_if(original.patterns, [&](const auto& pattern) { return pattern.spelling.offset >= original.name.offset; });
        return all.subspan(std::min(all.size(), static_cast<std::size_t>(first - original.patterns.begin())));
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
