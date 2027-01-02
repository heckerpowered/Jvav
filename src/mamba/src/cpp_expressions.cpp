#include "cpp_imports.h"
#include <cpp_profiles.h>
#include "clang_ast.h"
#include "clang_tools.h"

#include <code_analysis/compilation.h>
#include <messages.h>

#include <algorithm>
#include <charconv>
#include <sstream>

namespace mamba {
    namespace {
        using cpp::call;
        using cpp::call_kind;
        using cpp::resolution;

        struct site {
            std::size_t file;
            source_span span;
            bool statement;
        };

        using requests = std::map<call, std::vector<site>>;

        std::string scalar_name(type_symbol type) {
            if (type == type_symbol::char8) return "char";
            if (type == type_symbol::string) return "string";
            for (const auto& builtin : builtin_types)
                if (builtin.type == type && cpp::scalar_types.contains(std::string(builtin.name))) return std::string(builtin.name);
            return {};
        }

        void reject(cpp_binding_plan& plan, const site& where, std::string message) {
            plan.errors.push_back({where.file, where.span.offset, where.span.length, std::move(message)});
        }

        const cpp::binding* receiver_type(const compilation_context& context, type_symbol type,
                                         const cpp_binding_plan& plan, call& query) {
            if (!is_class_type(type)) return nullptr;
            const auto& record = context.declarations.native_definition(type);
            if (!record.cpp_object) return nullptr;
            auto name = std::string_view(record.name).substr(4);
            name = name.substr(0, name.find('<'));
            const auto found = std::ranges::find(plan.api.classes, name, &cpp::binding::name);
            if (found == plan.api.classes.end()) return nullptr;
            query.qualified = found->qualified;
            query.receiver = found->name;
            const auto& args = context.files[record.file_index].record_arguments;
            if (const auto it = args.find(type); it != args.end()) {
                for (const auto& arg : it->second) {
                    auto scalar = scalar_name(arg.type);
                    if (scalar.empty()) return nullptr;
                    query.types.push_back(std::move(scalar));
                }
            }
            return query.types.size() == found->arity ? &*found : nullptr;
        }

        // Discovery only. Leave the original syntax untouched so the normal
        // overload resolver handles index access, assignment and safety checks.
        std::optional<call_expression> index_call(const syntax_tree& tree, node_id node) {
            const auto& syntax = tree[node].value;
            const auto* update = std::get_if<assignment_expression>(&syntax);
            const auto* index = std::get_if<subscript_expression>(update ? &tree[update->target].value : &syntax);
            if (!index || !index->additional.empty() || index->assignment_target != (update != nullptr)) return {};
            call_expression call{index->site, {index->array, index->index}};
            call.method = true;
            if (update) call.arguments.push_back(update->value);
            return call;
        }

        void collect(const cpp_header_environment& environment, cpp_binding_plan& plan,
                     const compilation_context& context, std::size_t file_index, std::string_view source,
                     const language_pack& language, requests& pending) {
            const auto& file = context.files[file_index];
            const auto& nodes = file.syntax.tree.nodes;
            const bool imported = std::ranges::contains(file.scope.imports, "cpp");
            std::set<std::size_t> statements;
            for (const auto& node : nodes) {
                if (const auto* statement = std::get_if<expression_statement>(&node.value))
                    statements.insert(statement->expression.index);
            }
            for (std::size_t i = 0; i < nodes.size(); ++i) {
                const auto* syntax = std::get_if<call_expression>(&nodes[i].value);
                std::optional<call_expression> index;
                if (!syntax) {
                    index = index_call(file.syntax.tree, {i});
                    if (!index) continue;
                    syntax = &*index;
                }
                if (syntax->invoke_value || syntax->implicit_receiver || !syntax->name.length) continue;
                if (syntax->name.offset + syntax->name.length > source.size()) continue;
                const auto bound = file.symbol_for({i});
                const bool local = bound && context.c_calls.cpp_binding_file != bound->file_index;
                if (local && !syntax->method) continue;
                call query{};
                const auto has_object_argument = [&] {
                    for (std::size_t j = query.kind == call_kind::method; j < syntax->arguments.size(); ++j) {
                        const auto* value = file.expression_for(syntax->arguments[j]);
                        if (value && is_class_type(value->type) && context.declarations.native_definition(value->type).cpp_object) return true;
                    }
                    return false;
                };
                auto spelling = path_name(syntax->name.text(source));
                const cpp::binding* record = nullptr;
                if (const auto ctor = file.record_constructors.find(i); ctor != file.record_constructors.end()) {
                    query.kind = call_kind::constructor;
                    record = receiver_type(context, ctor->second, plan, query);
                    if (!record || record->trusted) continue;
                } else if (syntax->method && !syntax->arguments.empty()) {
                    const auto* self = file.expression_for(syntax->arguments.front());
                    if (!self) continue;
                    query.kind = call_kind::method;
                    query.name = syntax->protocol_member.empty() ? spelling : std::string(syntax->protocol_member);
                    record = receiver_type(context, self->type, plan, query);
                    if (index) {
                        if (!record || record->trusted || local) continue;
                        query.indexing = syntax->arguments.size() == 2 ? cpp::subscript::read : cpp::subscript::write;
                        query.name = query.indexing == cpp::subscript::read ? cpp::profiles::subscript_reader : "operator[]";
                    } else if (!clang_ast::identifier(query.name)) continue;
                    const auto& members = environment.catalog.members;
                    const auto owner = members.find(query.qualified);
                    if (query.indexing != cpp::subscript::write && (!record || owner == members.end() || !owner->second.contains(query.name))) {
                        if (index) continue;
                        // Only synthesize a free binding for an unresolved name
                        // or a previous free binding. Never replace a failed
                        // member/extension call with an unrelated overload.
                        if (local || syntax->instruction != instruction_kind::none || !syntax->protocol_member.empty()) continue;
                        bool ambiguous = false;
                        if (context.lookup_extension(file.scope, self->type, self->scalar, spelling, ambiguous) || ambiguous) continue;
                        const auto visible = context.lookup_call(file.scope, spelling, ambiguous);
                        if (ambiguous || (visible != context.functions.end() && context.c_calls.cpp_binding_file != visible->second.file_index)) continue;
                        record = nullptr;
                        query = {};
                    }
                }
                if (query.kind == call_kind::function) {
                    if (!syntax->template_arguments.empty() || !syntax->protocol_member.empty()) continue;
                    if (spelling.starts_with("cpp.")) spelling.erase(0, 4);
                    else if (!imported) continue;
                    query.name = cpp_import_name(spelling);
                    if (!clang_ast::identifier(query.name) || lookup_type(query.name) != type_symbol::error) continue;
                    if (bound && !has_object_argument() && std::ranges::none_of(plan.applied, [&](const auto& previous) {
                        return previous.first.kind == call_kind::function && previous.first.name == query.name;
                    })) continue;
                    query.kind = call_kind::function;
                    query.qualified = environment.catalog.qualify(spelling);
                    if (query.qualified.empty()) {
                        const auto entry = environment.catalog.paths.find(spelling);
                        if (entry != environment.catalog.paths.end() && entry->second.size() > 1) {
                            auto example = *entry->second.begin();
                            for (auto pos = example.find("::"); pos != example.npos; pos = example.find("::", pos + 1))
                                example.replace(pos, 2, ".");
                            reject(plan, {file_index, syntax->name, false}, language(msg::cpp_ambiguous, spelling, "cpp." + example));
                        }
                        continue;
                    }
                    if (environment.catalog.members.contains(query.qualified)) continue;
                }
                // A predeclared scalar overload does not cover a C++ handle.
                // Keep the audited container signatures closed to extra overloads.
                if (record && std::ranges::any_of(record->operations, [&](const cpp::operation& op) {
                    return op.indexing == query.indexing && op.name == query.name && op.instances.empty();
                }) && (record->trusted || !has_object_argument())) continue;
                const site where{file_index, syntax->name, statements.contains(i)};
                bool ready = true;
                for (std::size_t j = query.kind == call_kind::method; j < syntax->arguments.size(); ++j) {
                    const auto* value = file.expression_for(syntax->arguments[j]);
                    if (!value || value->type == type_symbol::error) {
                        ready = false;
                        break;
                    }
                    auto argument = scalar_name(value->type);
                    if (argument.empty()) {
                        call object{};
                        if (!receiver_type(context, value->type, plan, object)) {
                            reject(plan, where, language(msg::cpp_abi_type, context.declarations.spelling(value->type)));
                            ready = false;
                            break;
                        }
                        argument = cpp::specialize(object.receiver, object.types, false);
                        query.objects.emplace(argument, cpp::specialize(object.qualified, object.types, true));
                    }
                    query.arguments.push_back(std::move(argument));
                }
                if (ready && (plan.initial_api || !plan.applied.contains(query))) pending[std::move(query)].push_back(where);
            }
        }

        std::string expression(const call& query) {
            const auto type = "::" + cpp::specialize(query.qualified, query.types, true);
            std::vector<std::string> arguments;
            for (const auto& name : query.arguments) {
                // An imported handle denotes a live object, even when the
                // Jvav expression producing the handle is a temporary.
                const auto object = query.objects.find(name);
                const auto native = object == query.objects.end() ? cpp::scalar_types.at(name) : "::" + object->second + "&";
                arguments.push_back("std::declval<" + native + ">()");
            }
            if (query.kind == call_kind::method)
                return cpp::invocation("std::declval<" + type + "&>()", query.name, arguments, query.indexing);
            return cpp::invocation(query.kind == call_kind::constructor ? "new " + type : type, {}, arguments);
        }

        // All argument types are taken from the semantic model. decltype asks
        // Clang to perform lookup, deduction, constraints and overload selection
        // without executing the user's code. One query covers an entire layer
        // of calls, including overloaded calls with different argument types.
        void probe(cpp_header_environment& env, const requests& pending, const language_pack& language) {
            constexpr std::string_view prefix = "jvav_cpp_expression_";
            std::vector<const call*> batch;
            std::string text = env.includes + "#include <cstdint>\n#include <string>\n#include <type_traits>\n#include <utility>\n";
            for (const auto& [query, sites] : pending) {
                if (env.checked.contains(query)) continue;
                const auto number = std::to_string(batch.size());
                batch.push_back(&query);
                text += "#line 1 \"jvav-call-" + number + "\"\n";
                if (query.kind == call_kind::constructor) {
                    const auto type = cpp::specialize(query.qualified, query.types, true);
                    text += "static_assert(std::is_nothrow_destructible_v<::" + type +
                        ">, \"C++ objects require an accessible nonthrowing destructor\");\n";
                }
                const auto raw = "jvav_cpp_raw_" + number;
                const auto alias = std::string(prefix) + number;
                text += "using " + raw + " = decltype(" + expression(query) + ");\n";
                text += "using " + alias + " = std::remove_cvref_t<" + raw + ">;\n";
                // Inspect the original value category before removing cv/ref.
                // A reference result never transfers the referent's lifetime.
                text += "using " + alias + "_owned = std::conditional_t<std::is_class_v<" + raw + "> && std::is_nothrow_destructible_v<" + raw + ">, int, void>;\n";
            }
            if (batch.empty()) return;
            std::string diagnostics;
            const auto bytes = run_clang(env.command, clang_query::cpp_expressions,
                "<import cpp>", language, text, &diagnostics);
            std::vector<resolution> answers(batch.size());
            clang_ast::parse_dump(bytes, [&](const auto& node) {
                const auto name = clang_ast::field(node, "name");
                if (clang_ast::field(node, "kind") != "TypeAliasDecl" || !name.starts_with(prefix)) return;
                std::size_t index;
                const auto last = name.data() + name.size();
                const auto parsed = std::from_chars(name.data() + prefix.size(), last, index);
                if (parsed.ec != std::errc{} || index >= batch.size()) return;
                auto& answer = answers[index];
                const auto* type = node.if_contains("type");
                if (!type || !type->is_object()) return;
                if (parsed.ptr != last) {
                    if (std::string_view(parsed.ptr, last) == "_owned")
                        answer.owned_value = clang_ast::field(type->as_object(), "desugaredQualType") == "int";
                    return;
                }
                answer.native_result = clang_ast::field(type->as_object(), "desugaredQualType");
                if (answer.native_result.empty()) return;
                answer.result = batch[index]->kind == call_kind::constructor ? "void" : cpp::scalar(answer.native_result);
            });
            std::istringstream lines(diagnostics);
            for (std::string line; std::getline(lines, line);) {
                if (!line.starts_with("jvav-call-")) continue;
                const auto marker = line.find("error: ");
                if (marker == line.npos) continue;
                std::size_t index;
                if (std::from_chars(line.data() + 10, line.data() + marker, index).ec != std::errc{} ||
                    index >= batch.size() || !answers[index].error.empty()) continue;
                answers[index].error = line.substr(marker + 7);
            }
            for (std::size_t i = 0; i < batch.size(); ++i) env.checked.emplace(*batch[i], std::move(answers[i]));
        }

        // A factory can introduce a class which the source never names. Use
        // the same catalog and namespace checks as an explicit constructor.
        std::string object_result(cpp_header_environment& env, cpp::interface& api, const resolution& answer, const language_pack& language) {
            const auto& native = answer.native_result;
            if (!answer.owned_value || native.starts_with("std::") || !env.catalog.members.contains(native)) return {};
            auto record = std::ranges::find(api.classes, native, &cpp::binding::qualified);
            if (record == api.classes.end()) {
                auto path = native;
                for (auto pos = path.find("::"); pos != path.npos; pos = path.find("::", pos + 1))
                    path.replace(pos, 2, ".");
                auto name = std::string(short_name(path));
                if (env.catalog.qualify(name) != native) name = cpp_import_name(path);
                if (!clang_ast::identifier(name) || lookup_type(name) != type_symbol::error ||
                    cpp::scalar_types.contains(name) ||
                    std::ranges::find(api.classes, name, &cpp::binding::name) != api.classes.end()) return {};
                const auto& symbols = cpp::locate(env, native, language);
                api.classes.push_back({name, native, 0, false, symbols.declaration});
                record = std::prev(api.classes.end());
            }
            if (record->arity) return {};
            api.objects.emplace(record->name, record->qualified);
            return record->name;
        }

        void expose(cpp_header_environment& env, cpp::interface& api, const call& query, const std::string& result,
                    const language_pack& language) {
            api.objects.insert(query.objects.begin(), query.objects.end());
            cpp::operation op{query.name, result, {}};
            // A user header can change the selected overload, even for a
            // familiar short name. Only the system-only probe gets a profile.
            op.indexing = query.indexing;
            if (env.system_headers_only) op.safe_when = cpp::profiles::safe_when(query, result);
            const auto& symbols = cpp::locate(env, query.qualified, language);
            for (std::size_t i = 0; i < query.arguments.size(); ++i)
                op.parameters.push_back({"arg" + std::to_string(i), query.arguments[i]});
            if (query.kind == call_kind::function) {
                op.origin = symbols.declaration;
                op.origin.identifier = short_name(cpp_import_spelling(query.name));
                api.functions.emplace_back(query.qualified, std::move(op));
                return;
            }
            auto& record = *std::ranges::find(api.classes, query.receiver, &cpp::binding::name);
            if (record.origin.path.empty()) {
                record.origin = symbols.declaration;
                record.origin.identifier = short_name(cpp_import_spelling(query.receiver));
            }
            op.origin = symbols.origin(query.name, query.arguments.size());
            cpp::instance instance{query.types, query.arguments};
            // Each index operator needs a concrete return type. Keep exactly
            // the signature selected by Clang, including the receiver.
            if (op.indexing != cpp::subscript::none) {
                op.instances.emplace(std::move(instance), result);
                record.operations.push_back(std::move(op));
                return;
            }
            // Group calls by method and arity, then deduce any varying
            // parameters independently. In map<int,int>, equal scalar types
            // do not say whether a parameter represents the key or value.
            for (auto& existing : record.operations) {
                if (existing.instances.empty() || existing.indexing != op.indexing || existing.name != op.name || existing.parameters.size() != op.parameters.size()) continue;
                if (existing.safe_when != op.safe_when) existing.safe_when.reset();
                for (std::size_t i = 0; i < op.parameters.size(); ++i) {
                    if (existing.parameters[i].type != op.parameters[i].type) {
                        existing.parameters[i].type = "A" + std::to_string(i);
                        existing.parameters[i].inferred = true;
                    }
                }
                existing.instances.emplace(std::move(instance), result);
                if (existing.result != result) existing.result.clear();
                return;
            }
            op.instances.emplace(std::move(instance), result);
            record.operations.push_back(std::move(op));
        }
    }

    bool prune_cpp_headers(const cpp_header_environment& environment, cpp_header_index& bindings,
        const compilation_context& context, std::size_t binding_file) {
        std::set<std::size_t> selected;
        const auto mark = [&](symbol_id id) {
            if (id.file_index != binding_file || !std::holds_alternative<function_symbol>(context[id].value)) return;
            selected.insert(context.function_syntax(id).name.offset);
        };
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            if (i == binding_file) continue;
            const auto& file = context.files[i];
            for (const auto& [node, id] : file.bindings) mark(id);
            for (const auto& [node, id] : file.function_addresses) mark(id);
        }
        auto& api = bindings.plan->api;
        bool changed = std::erase_if(api.functions, [&](const auto& item) {
            return !selected.contains(item.second.declaration);
        }) != 0;
        for (auto& record : api.classes) {
            changed |= std::erase_if(record.operations, [&](const auto& op) {
                return !selected.contains(op.declaration);
            }) != 0;
        }
        if (changed) render_cpp_headers(environment, bindings);
        return changed;
    }

    std::span<const cpp_call_error> cpp_call_errors(const cpp_header_index& bindings) {
        return bindings.plan ? std::span<const cpp_call_error>(bindings.plan->errors) : std::span<const cpp_call_error>{};
    }

    bool resolve_cpp_calls(cpp_header_environment& env, cpp_header_index& bindings,
        const compilation_context& context, std::span<const std::string_view> sources, const language_pack& language) {
        auto& plan = *bindings.plan;
        plan.errors.clear();
        requests pending;
        for (std::size_t i = 0; i < sources.size(); ++i)
            if (!sources[i].empty()) collect(env, plan, context, i, sources[i], language, pending);
        if (plan.initial_api) {
            const bool unchanged = pending.size() == plan.applied.size() && std::ranges::all_of(pending, [&](const auto& item) {
                const auto previous = plan.applied.find(item.first);
                if (previous == plan.applied.end()) return false;
                if (!env.checked.at(item.first).result.empty()) return true;
                return (previous->second == "void") == std::ranges::all_of(item.second, &site::statement);
            });
            if (unchanged) {
                plan.initial_api.reset();
                return false;
            }
            // A changed overload, removed call or new use as a value can
            // alter the types of downstream expressions. Start from the
            // original declarations and reuse only checked Clang answers.
            plan.api = std::move(*plan.initial_api);
            plan.initial_api.reset();
            plan.applied.clear();
            render_cpp_headers(env, bindings);
            return true;
        }
        if (pending.empty()) {
            if (env.editor && plan.errors.empty()) env.previous = bindings.plan;
            return false;
        }
        probe(env, pending, language);
        bool changed = false;
        for (const auto& [query, sites] : pending) {
            const auto& answer = env.checked.at(query);
            auto result = answer.result;
            if (result.empty() && !answer.native_result.empty() && std::ranges::all_of(sites, &site::statement))
                result = "void"; // Discard a non-scalar temporary inside C++.
            if (result.empty() && answer.error.empty()) result = object_result(env, plan.api, answer, language);
            if (result.empty() || !answer.error.empty()) {
                const auto name = query.kind == call_kind::method ? query.qualified + "::" + query.name : query.qualified;
                const auto reason = !answer.error.empty() ? answer.error : !answer.native_result.empty() ?
                    language(msg::cpp_abi_type, answer.native_result) : language(msg::cpp_no_overload);
                for (const auto& where : sites) reject(plan, where, language(msg::cpp_expression, name, reason));
                continue;
            }
            expose(env, plan.api, query, result, language);
            plan.applied.emplace(query, result);
            changed = true;
        }
        if (changed) render_cpp_headers(env, bindings);
        return changed;
    }
} // namespace mamba
