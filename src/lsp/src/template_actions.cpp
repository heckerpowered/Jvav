#include <analysis.h>
#include <code_analysis/binding/operators.h>

#include <algorithm>
#include <stdexcept>

namespace jvav {
    using namespace mamba;

    namespace {
        bool editable(std::string_view uri) {
            return uri.starts_with("file:") || uri.starts_with("untitled:");
        }

        bool identifier(std::string_view text) {
            if (text.empty() || text.starts_with("__")) return false;
            for (auto keyword : { "auto", "view", "class", "private", "public", "null", "sizeof", "alignof", "offsetof", "requires", "ensures", "in" })
                if (text == keyword) return false;
            return std::visit([&](const auto& tokens) {
                return !tokens.kinds.empty() && tokens.kinds.front() == token_kind::identifier &&
                       tokens.starts.front() == 0 && tokens.lengths.front() == text.size();
            }, lex({ 0, text }));
        }

        auto key(template_source source) {
            return std::pair{ source.file_index, source.node_index };
        }

        std::string count_label(std::size_t n, std::string_view what) {
            return std::to_string(n) + " " + std::string(what) + (n == 1 ? "" : "s");
        }
    }

    json::array analysis::code_lenses(std::size_t index) const {
        struct counts {
            std::size_t uses = 0, specializations = 0, instances = 0;
        };
        std::map<std::pair<std::size_t, std::size_t>, counts> totals;
        json::array result;
        for (const auto& [node, info] : context.files[index].template_definitions)
            totals.try_emplace(std::pair{ index, node });
        if (totals.empty()) return result;
        // Count each source occurrence once even when several copies of a
        // template body refer to the same family.
        auto record = [&](const name_target& target, auto visit) {
            const auto origin = template_origin(target);
            if (!origin) return;
            visit(key(*origin));
            if (const auto primary = primary_of(target); primary && primary != origin) visit(key(*primary));
        };
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto& unit = context.files[i];
            for (const auto& [node, info] : unit.template_definitions) {
                if (info.primary != template_source{ i, node } && totals.contains(key(info.primary)))
                    ++totals.at(key(info.primary)).specializations;
            }
            auto count = [&](auto source) {
                if (auto it = totals.find(source); it != totals.end()) ++it->second.instances;
            };
            for (const auto& [id, args] : unit.function_arguments) record(symbol_id{ i, id }, count);
            for (const auto& [type, args] : unit.record_arguments) record(type, count);
            for (const auto& name : files[i].names) {
                if (name.declaration) continue;
                std::set<std::pair<std::size_t, std::size_t>> seen;
                auto use = [&](auto source) {
                    auto it = totals.find(source);
                    if (it != totals.end() && seen.insert(source).second) ++it->second.uses;
                };
                record(name.target, use);
                for (const auto& selection : name.selections) record(selection, use);
            }
        }
        for (const auto& name : files[index].names) {
            if (!name.declaration) continue;
            const auto origin = template_origin(name.target);
            if (!origin || !totals.contains(key(*origin))) continue;
            const auto& n = totals.at(key(*origin));
            if (!n.uses && !n.specializations && !n.instances) continue;
            const auto span = range(index, name.span);
            const json::object params{ { "textDocument", json::object{ { "uri", files[index].uri } } }, { "position", span.at("start") } };
            auto lens = [&](std::string title, std::string_view command) {
                result.push_back(json::object{ { "range", span }, { "command", json::object{
                    { "title", title }, { "command", command }, { "arguments", json::array{ params } } } } });
            };
            lens(count_label(n.uses, "reference"), "jvav.showTemplateReferences");
            if (primary_of(name.target) == origin)
                lens(count_label(n.specializations, "specialization"), "jvav.showTemplateInstances");
            else lens("Primary template", "jvav.showTemplateInstances");
            lens(count_label(n.instances, "instance"), "jvav.showTemplateInstances");
            if (n.instances) lens("Preview expansion", "jvav.previewTemplate");
        }
        return result;
    }

    json::value analysis::rename(std::size_t index, const occurrence& name, const json::value* replacement) const {
        if (const auto* id = std::get_if<symbol_id>(&name.target); id && std::holds_alternative<parameter_symbol>(context[*id].value)) {
            const auto* declaration = files[id->file_index].name_at(context[*id].name_span.offset);
            if (declaration && same_field(declaration->target, name.target)) {
                auto label = name;
                label.target = declaration->target;
                return rename(index, label, replacement);
            }
        }
        const auto family = primary_of(name.target);
        const auto* binding = std::get_if<binding_name>(&name.target);
        const auto* field = std::get_if<field_name>(&name.target);
        std::optional<source_span> scope;
        auto scope_file = field ? field->owner.file_index : index;
        if (binding) {
            const auto& local = files[binding->file_index].locals.at(binding->offset);
            // These declarations can have specializations and uses outside the local scope.
            if (local.kind == binding_kind::alias || local.kind == binding_kind::interface_name) return nullptr;
            if (local.label_target && replacement && find_register(*local.label_target, replacement->as_string())) return nullptr;
            scope = local.scope;
        }
        if (field) {
            const auto& record = std::get<native_type_declaration>(definition(field->owner).value);
            if (!field->declaration(record).name.length) return nullptr;
            scope = definition(field->owner).span;
        }
        bool function = false;
        if (!family && !scope) {
            const auto* id = std::get_if<symbol_id>(&name.target);
            if (!id) return nullptr;
            scope_file = id->file_index;
            if (const auto* fn = std::get_if<function_symbol>(&context[*id].value)) {
                const auto& decl = context.function_syntax(*id);
                if (!decl.body() || decl.is_lambda || decl.destructor || decl.constructor != constructor_kind::none ||
                    decl.overloaded_operator != token_kind::bad_token || decl.is_instruction || decl.modifiers.dispatch() ||
                    !decl.accessor_name.empty() || !fn->overrides.empty() || !fn->dispatch_targets.empty() ||
                    decl.name.text(*files[scope_file].text) == "main") return nullptr;
                function = true;
                scope = context.files[scope_file].syntax.tree[fn->declaration].span;
            }
            const auto* param = std::get_if<parameter_symbol>(&context[*id].value);
            if (param) {
                if (const auto owner = template_origin(param->function)) scope = definition(*owner).span;
            }
            if (!scope) {
                scope = local_rename_scope(*id);
                if (scope) scope_file = id->file_index;
            }
            if (!scope) {
                // Named VM slots share the source declaration. Limit the
                // rename and its collision checks to the enclosing function.
                const auto& unit = context.files[id->file_index];
                const auto slot = std::ranges::find_if(unit.instruction_slots, [&](const auto& entry) { return entry.second == *id; });
                if (slot == unit.instruction_slots.end()) return nullptr;
                const auto position = context[*id].name_span.offset;
                const auto use = slot->first.second;
                for (const auto& node : unit.syntax.tree.nodes) {
                    if (!std::holds_alternative<function_declaration>(node.value)) continue;
                    if (node.span.offset <= position && position < use && use < node.span.offset + node.span.length) {
                        scope = node.span;
                        break;
                    }
                }
                if (!scope) return nullptr;
            }
        }
        const auto old = name.span.text(*files[index].text);
        const std::string_view word = replacement ? std::string_view(replacement->as_string()) : old;
        if (!family && !binding && !field && (!identifier(old) || old == "this" || old == "super")) return nullptr;
        if (replacement && !identifier(word)) return nullptr;
        auto matches = [&](const name_target& target) {
            if (family) return primary_of(target) == family;
            if (field) return same_field(name.target, target);
            return target == name.target;
        };
        auto shorthand_field = [&](const name_target& target) -> std::optional<field_name> {
            const auto* id = std::get_if<symbol_id>(&target);
            const auto* local = id ? std::get_if<variable_symbol>(&context[*id].value) : nullptr;
            if (!local) return {};
            const auto& unit = context.files[id->file_index];
            const auto& tree = unit.syntax.tree;
            const auto* decl = std::get_if<variable_declaration>(&tree[local->declaration].value);
            const auto* access = decl ? std::get_if<unary_expression>(&tree[decl->initializer].value) : nullptr;
            if (!access || !access->named_binding || access->operator_span.offset != decl->name.offset) return {};
            const auto* source = unit.expression_for(access->operand);
            return source ? find_field(source->type, old) : std::nullopt;
        };
        json::object changes;
        bool declared = false;
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto& file = files[i];
            json::array edits;
            bool conflict = false;
            for (const auto& hit : file.names) {
                const auto spelling = hit.span.text(*file.text);
                // Renaming either half of [x] must preserve the other half.
                if (replacement && word != old && hit.declaration && spelling == old) {
                    const auto member = shorthand_field(hit.target);
                    const bool rename_local = matches(hit.target);
                    if (member && (rename_local || (field && matches(*member)))) {
                        if (!editable(file.uri)) return nullptr;
                        declared |= rename_local;
                        const auto alias = rename_local ? std::string(old) + ": " + std::string(word)
                                                        : std::string(word) + ": " + std::string(old);
                        edits.push_back(json::object{ { "range", range(i, hit.span) }, { "newText", alias } });
                        continue;
                    }
                }
                if (!matches(hit.target)) {
                    if (std::ranges::any_of(hit.selections, matches)) return nullptr;
                    if (replacement && word != old && spelling == word) {
                        if (function) conflict = true;
                        if (family && hit.declaration && context.files[i].scope.name == context.files[family->file_index].scope.name &&
                            (primary_of(hit.target) || std::holds_alternative<type_symbol>(hit.target))) return nullptr;
                        if (scope && i == scope_file && hit.span.offset >= scope->offset &&
                            hit.span.offset < scope->offset + scope->length) return nullptr;
                    }
                    continue;
                }
                // Never rewrite a shared dependent access for just one of its possible targets.
                if (spelling != old || !editable(file.uri) || !std::ranges::all_of(hit.selections, matches)) return nullptr;
                declared |= hit.declaration;
                if (replacement) edits.push_back(json::object{ { "range", range(i, hit.span) }, { "newText", word } });
            }
            if (edits.empty()) continue;
            if (conflict) return nullptr;
            if (word != old) {
                bool ambiguous = false;
                const auto& ns = context.files[i].scope;
                const auto& types = context.declarations;
                if ((family || binding || function) && (types.resolve(ns, word, ambiguous) != type_symbol::error ||
                    ambiguous || types.scalar(ns, word) || lookup_template(i, word))) return nullptr;
                if ((family || function) && (ns.lookup_function(context.functions, word, ambiguous) != context.functions.end() || ambiguous))
                    return nullptr;
            }
            changes[file.uri] = std::move(edits);
        }
        if (!declared) return nullptr;
        if (!replacement) return json::object{ { "range", range(index, name.span) }, { "placeholder", old } };
        return json::object{ { "changes", std::move(changes) } };
    }

    json::array analysis::code_actions(std::size_t index, const json::value& params) const {
        const auto& requested = params.at("range");
        const auto first = byte_offset(index, requested.at("start"));
        const auto last = byte_offset(index, requested.at("end"));
        const auto& action_context = params.at("context").as_object();
        const auto* only = action_context.if_contains("only");
        const auto* trigger = action_context.if_contains("triggerKind");
        const bool automatic = trigger && *trigger == 2;
        const auto& file = files[index];
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        json::array result;
        auto allowed = [&](std::string_view kind) {
            return !only || std::ranges::any_of(only->as_array(), [&](const json::value& item) {
                const std::string_view prefix = item.as_string();
                return kind == prefix || (kind.starts_with(prefix) && kind.substr(prefix.size()).starts_with('.'));
            });
        };
        auto edit = [&](std::string_view kind, std::string title, std::size_t owner, source_span where, std::string replacement) {
            if (!allowed(kind) || !editable(files[owner].uri)) return;
            json::object change{ { "range", range(owner, where) }, { "newText", replacement } };
            json::object changes{ { files[owner].uri, json::array{ std::move(change) } } };
            result.push_back(json::object{ { "title", title }, { "kind", kind },
                { "edit", json::object{ { "changes", std::move(changes) } } } });
        };
        if (allowed("quickfix") && editable(file.uri)) {
            suggest_import_fixes(result, index, first, last);
            for (const auto& issue : unit.binding_diagnostics) {
                if (issue.numeric_cast == type_symbol::error || issue.has_context()) continue;
                const auto span = issue.span;
                if (!span.length || span.offset > last || span.offset + span.length < first || span.offset + span.length > file.text->size()) continue;
                auto operand = std::string(span.text(*file.text));
                // Keep the entire offending expression as the operand of "as".
                // An identifier, literal or existing group needs no extra pair.
                const bool grouped = std::ranges::any_of(tree.nodes, [&](const auto& node) {
                    if (node.span.offset != span.offset || node.span.length != span.length) return false;
                    return std::holds_alternative<parenthesized_expression>(node.value) || std::holds_alternative<literal_expression>(node.value) ||
                        std::holds_alternative<name_expression>(node.value) || std::holds_alternative<qualified_name_expression>(node.value);
                });
                if (!grouped) operand = "(" + operand + ")";
                const auto cast = "as " + context.declarations.spelling(issue.numeric_cast);
                const auto title = instructions.localized(is_floating(issue.numeric_cast) ? "Allow rounding" : "Convert explicitly");
                edit("quickfix", std::string(title) + " (" + cast + ")", index, span, "(" + operand + " " + cast + ")");
            }
        }
        // Verifying a rewrite rebinds the entire project. Reserve that work
        // for explicit Quick Fix and Refactor requests so lightbulb refreshes
        // cannot hold up diagnostics for the next edit.
        if (!automatic && editable(file.uri) && (allowed("refactor.rewrite") || allowed("quickfix"))) {
            for (auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto span = tree[member].span;
                if (first < span.offset || last > span.offset + span.length || !std::holds_alternative<function_declaration>(tree[member].value)) continue;
                const auto id = unit.symbol_for(member);
                if (!id || !std::holds_alternative<function_symbol>(context[*id].value)) continue;
                std::vector<std::string_view> sources;
                for (const auto& input : files) sources.emplace_back(*input.text);
                if (const auto change = proof::simplify(context, *id, sources))
                    edit(allowed("refactor.rewrite") ? "refactor.rewrite" : "quickfix", change->title, index, change->range, change->replacement);
                break;
            }
        }
        const auto* hit = file.name_at(first);
        const call_expression* call = nullptr;
        std::size_t call_index = 0;
        for (std::size_t j = 0; j < tree.root.index; ++j) {
            const auto& node = tree.nodes[j];
            if (first < node.span.offset || last > node.span.offset + node.span.length) continue;
            const auto* candidate = std::get_if<call_expression>(&node.value);
            if (!candidate || !candidate->name.length) continue;
            const auto* name = file.name_at(candidate->name.offset + candidate->name.length - 1);
            if (!name || !primary_of(name->target)) continue;
            hit = name;
            call = candidate;
            call_index = j;
            break;
        }
        if (!hit || !primary_of(hit->target)) return result;
        if (call) {
            const auto end = call->name.offset + call->name.length;
            const auto id = unit.symbol_for({ call_index });
            if (id && context.files[id->file_index].function_arguments.contains(id->index)) {
                const auto args = call_template_arguments(*id);
                const auto supplied = call->template_arguments.size();
                if (supplied < args.size()) {
                    // Preserve any explicit expressions and comments already present.
                    const auto suffix = instance_name("", args.subspan(supplied));
                    if (!supplied) {
                        edit("refactor.rewrite", "Insert template arguments " + suffix, index, { end, 0 }, suffix);
                    } else {
                        const auto span = tree[call->template_arguments.back()].span;
                        edit("refactor.rewrite", "Complete template arguments", index, { span.offset + span.length, 0 },
                             ", " + suffix.substr(1, suffix.size() - 2));
                    }
                }
            } else if (call->template_arguments.empty() && allowed("quickfix")) {
                const auto primary = *primary_of(hit->target);
                const auto* fn = std::get_if<function_declaration>(&definition(primary).value);
                // Only offer a type that all occurrences of the parameter can accept.
                // Value parameters and pointer patterns need an explicit user choice.
                if (fn && fn->parameters.size() == call->arguments.size() && fn->patterns.size() == 1 &&
                    !fn->patterns.front().value_type && !fn->patterns.front().pack) {
                    const std::string_view source = *files[primary.file_index].text;
                    const auto parameter = fn->patterns.front().spelling.text(source);
                    std::set<type_symbol> types;
                    for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                        if (fn->parameters[i].type.text(source) != parameter) continue;
                        const auto* arg = unit.expression_for(call->arguments[i]);
                        if (!arg || arg->scalar || arg->type == type_symbol::error || fn->parameters[i].borrow != borrow_kind::none) {
                            types.clear();
                            break;
                        }
                        types.insert(arg->type);
                    }
                    if (types.size() > 1) {
                        for (auto type : types) {
                            if (type == type_symbol::null_pointer || !std::ranges::all_of(types, [&](auto from) {
                                return mamba::detail::conversion_to(from, type).has_value();
                            })) continue;
                            const auto args = "<" + context.declarations.spelling(type) + ">";
                            edit("quickfix", "Resolve conflicting deductions with " + args, index, { end, 0 }, args);
                        }
                    }
                }
            }
        }
        if (!allowed("refactor.extract")) return result;
        if (!hit->declaration && !std::holds_alternative<type_symbol>(hit->target)) {
            const auto* id = std::get_if<symbol_id>(&hit->target);
            if (!id || !context.files[id->file_index].function_arguments.contains(id->index)) return result;
        }
        for (const auto& target : instances(*hit)) {
            const auto origin = *template_origin(target);
            const auto& owner = context.files[origin.file_index];
            const auto& info = owner.template_definitions.at(origin.node_index);
            if (info.parameters.empty() || !editable(files[origin.file_index].uri)) continue;
            const auto& node = definition(origin);
            if (const auto* fn = std::get_if<function_declaration>(&node.value)) {
                if (fn->extension || !fn->contracts.conditions.empty() || !fn->contracts.ownership.empty() ||
                    !fn->contracts.memory.empty() || fn->contracts.accepts_all) continue;
            }
            const auto* id = std::get_if<symbol_id>(&target);
            const auto& arguments = id ? owner.function_arguments.at(id->index) : owner.record_arguments.at(std::get<type_symbol>(target));
            // Not every constant has a corresponding specialization pattern.
            if (arguments.empty() || std::ranges::any_of(arguments, [](const template_argument& arg) {
                if (std::holds_alternative<std::monostate>(arg.value)) return arg.type == type_symbol::error;
                if (std::holds_alternative<constant_array>(arg.value) || std::holds_alternative<static_address>(arg.value)) return true;
                if (std::holds_alternative<constant_string>(arg.value)) return arg.type != type_symbol::string;
                return arg.type == type_symbol::char8 || arg.type == type_symbol::char16 || arg.type == type_symbol::char32;
            })) continue;
            if (std::ranges::any_of(owner.binding_diagnostics, [&](const auto& error) {
                return error.severity == diagnostic_severity::error && ((id && error.instance == *id) ||
                    (error.span.offset >= node.span.offset && error.span.offset < node.span.offset + node.span.length));
            })) continue;
            const auto title = instance_title(target);
            std::string source;
            try {
                source = expanded_source(target, true);
            } catch (const std::length_error&) {
                continue;
            }
            if (source.empty()) continue;
            edit("refactor.extract", "Generate specialization for " + title, origin.file_index,
                 { node.span.offset + node.span.length, 0 }, "\n\n" + source);
        }
        return result;
    }
} // namespace jvav
