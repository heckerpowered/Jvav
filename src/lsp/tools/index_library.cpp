#include <analysis.h>
#include <code_analysis/lexer/lexer.h>
#include <code_analysis/standard_library.h>

#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <tuple>
#include <unordered_map>

namespace jvav {
    // Store facts by source position and qualified name, never compilation IDs.
    // Identical records across targets share one row with a target mask.
    struct library_index_builder {
        using signature = std::tuple<std::size_t, std::string, std::string, std::string, bool, bool, std::string, std::string, std::string>;
        std::map<std::string, std::map<signature, unsigned>> signatures;
        using completion = std::tuple<bool, std::string, std::string, std::string, bool, bool, unsigned>;
        std::map<std::string, std::map<completion, unsigned>> names;
        std::map<std::string, unsigned> static_imports;
        std::map<std::string, std::map<std::pair<std::string, std::string>, unsigned>> members;
        std::map<std::pair<std::string, std::string>, unsigned> exclusions;

        std::map<std::string, std::vector<library_constant>> constants;
        std::map<std::string, std::pair<std::string, std::size_t>> constant_paths;
        std::unordered_map<std::string_view, unsigned> occurrences;
        using exceptions = std::set<std::pair<std::string, std::int32_t>>;
        struct effect {
            std::size_t offset;
            std::string name;
            bool pure, noalloc, isolated;
            exceptions raises;
            auto operator<=>(const effect&) const = default;
        };
        std::map<std::string, unsigned> effect_modules;
        std::map<std::string, unsigned> checked_modules;
        std::map<std::string, std::map<effect, unsigned>> effects;
        using location = std::pair<std::string, std::size_t>;
        using method_key = std::pair<std::string, std::string>;
        std::map<method_key, std::set<location>> overloads;
        std::set<method_key> values, variadic, mixed;
        std::set<location> constant_functions;
        std::set<std::string> ordinary_modules;
        std::map<location, std::map<std::string, unsigned>> fields;
        std::map<std::string, std::set<location>> coroutines;

        library_index_builder() {
            // Keep any constant used by another declaration in the binder.
            for (const auto& file : mamba::all_library_sources()) {
                std::visit([&](const auto& tokens) {
                    for (std::size_t i = 0; i < tokens.kinds.size(); ++i)
                        if (tokens.kinds[i] == mamba::token_kind::identifier)
                            ++occurrences[file.text.substr(tokens.starts[i], tokens.lengths[i])];
                }, mamba::lex({0, file.text}));
            }
        }

        void collect_constants(const analysis& snapshot, std::size_t index) {
            const auto& file = snapshot.files[index];
            if (!file.uri.starts_with("jvav-stdlib:/stdlib/system/") || constants.contains(file.uri)) return;
            if (!file.uri.contains("/headers/") && !file.uri.contains("/windows/wdk/")) return;
            auto& entries = constants[file.uri];
            const std::string_view text = *file.text;
            const auto& unit = snapshot.context.files[index];
            for (std::size_t i = 0; i < unit.symbols.size(); ++i) {
                const auto& symbol = unit.symbols[i];
                const auto* var = std::get_if<mamba::variable_symbol>(&symbol.value);
                if (!var || occurrences[symbol.name] != 1) continue;
                const auto span = unit.syntax.tree[var->declaration].span;
                const auto line = span.text(text);
                if (!line.starts_with("constexpr val ") || line.contains('\n') || (span.offset && text[span.offset - 1] != '\n')) continue;
                if (span.offset + span.length < text.size() && text[span.offset + span.length] != '\n') continue;
                const auto detail = snapshot.signature({index, i});
                if (!line.starts_with(detail + " = ") || !snapshot.context.constants.contains(mamba::qualify(unit.scope.name, symbol.name))) continue;
                constant_paths.emplace(mamba::qualify(unit.scope.name, symbol.name), std::pair{file.uri, entries.size()});
                entries.push_back({static_cast<unsigned>(span.offset), static_cast<unsigned>(span.length), static_cast<unsigned>(symbol.name.size()), static_cast<unsigned>(detail.size()), 0, 0});
            }
        }

        // Only identifiers unique across the bundle are eligible. A target
        // or local replacement can remove entries without changing either order.
        void order_constants() {
            std::map<std::string_view, library_constant*> labels;
            unsigned position = 0;
            for (const auto& [path, location] : constant_paths) {
                auto& entry = constants.at(location.first).at(location.second);
                entry.path_order = position++;
                labels.emplace(mamba::short_name(path), &entry);
            }
            position = 0;
            for (const auto& [label, entry] : labels) entry->label_order = position++;
        }

        // Even when constants are removed for auto-imports, a dynamic
        // import, a contract or a generated body can require a global pass.
        static bool static_imports_only(const mamba::compilation_unit_result& unit) {
            if (!unit.template_definitions.empty() || unit.syntax.has_errors() || unit.syntax.has_exception_syntax) return false;
            bool found = false;
            for (const auto& node : unit.syntax.tree.nodes) {
                const auto* fn = std::get_if<mamba::function_declaration>(&node.value);
                if (!fn) continue;
                if (!fn->external() || fn->external()->dynamic() || fn->owner.length || !fn->contracts.conditions.empty() ||
                    !fn->patterns.empty() || fn->body()) return false;
                found = true;
            }
            return found;
        }

        // An erased await may resume any coroutine with the matching result.
        // Analyze the importing module's closure in isolation. An index of the
        // entire library would mix in unrelated producers and their exceptions.
        void collect_effects(const std::string& space, unsigned targets, const mamba::compilation_context& context, std::span<const mamba::source_revision> sources, std::span<const std::string_view> paths) {
            checked_modules[space] |= targets;
            std::set<mamba::type_symbol> producers;
            for (const auto& [key, id] : context.functions) {
                const auto& decl = context.function_syntax(id);
                if (decl.asynchronous && !decl.template_origin && context.files[id.file_index].scope.name == space)
                    producers.insert(std::get<mamba::function_symbol>(context[id].value).return_type);
            }
            for (const auto& [key, id] : context.functions) {
                const auto& unit = context.files[id.file_index];
                if (unit.scope.name != space) continue;
                const auto& file = sources[id.file_index];
                const auto& fn = std::get<mamba::function_symbol>(context[id].value);
                const auto& decl = context.function_syntax(id);
                if (fn.default_inputs || decl.template_origin || decl.is_lambda || !decl.name.length || !decl.patterns.empty() ||
                    !unit.flow_for(fn.declaration) || !fn.dispatch_targets.empty() || decl.deduce_result) continue;
                const auto uri = "jvav-stdlib:/" + std::string(paths[id.file_index]);
                if (!decl.asynchronous) {
                    // Include ordinary helpers of instantiated templates.
                    // Keep implicit receivers and body-derived contracts live.
                    if (decl.has_receiver() && (!decl.extension || fn.mutable_receiver || fn.atomic_receiver ||
                        fn.parameters.empty() || !mamba::is_enum_type(std::get<mamba::parameter_symbol>(context[fn.parameters.front()].value).type))) continue;
                    if (decl.constructor != mamba::constructor_kind::none ||
                        decl.evaluation != mamba::evaluation_policy::ordinary ||
                        decl.overloaded_operator != mamba::token_kind::bad_token || fn.inferred_noreturn ||
                        fn.inferred != mamba::inferred_contracts{} || fn.references != mamba::reference_sources{} ||
                        std::ranges::any_of(decl.parameters, [](const auto& parameter) { return parameter.default_value.has_value(); })) continue;
                    if (context.declarations.awaited_type(fn.return_type) != mamba::type_symbol::error && !producers.contains(fn.return_type)) continue;
                } else {
                    coroutines[space].emplace(uri, decl.name.offset);
                }
                effect value{decl.name.offset, std::string(decl.name.text(file.text)), fn.inferred_pure, fn.inferred_noalloc, fn.inferred_isolated, {}};
                for (const auto& e : fn.exceptions) {
                    const auto name = e.type == mamba::type_symbol::void_type ? std::string{} : context.declarations.definition(e.type).name;
                    value.raises.emplace(name, e.ordinal);
                }
                effects[uri][std::move(value)] |= targets;
                if (decl.extension && decl.accessor_name.starts_with("$get$") && mamba::is_native_type(fn.return_type)) {
                    // Reading a stored field after a getter invokes no other method.
                    auto& result = fields[{uri, decl.name.offset}];
                    const auto& record = context.declarations.native_definition(fn.return_type);
                    for (std::size_t i = 0; i < record.fields.size(); ++i) {
                        if (i < record.visibility.size() && record.visibility[i] != mamba::member_visibility::public_) continue;
                        result[record.fields[i].first] |= targets;
                    }
                }
            }
        }

        void collect_effects() {
            // Only the selected sources vary by platform. Modules and targets
            // with identical dependencies can share a checked compilation.
            std::map<std::vector<std::string_view>, std::map<std::string, unsigned>> groups;
            for (const auto& [space, targets] : effect_modules) {
                const auto root = "import " + space;
                const std::string_view imports[]{root};
                for (unsigned i = 0; i < mamba::source_target_count; ++i) {
                    if (!(targets & (1u << i))) continue;
                    std::vector<std::string_view> paths;
                    for (const auto& file : mamba::standard_library_for(imports, {}, static_cast<mamba::source_target>(i))) paths.emplace_back(file.path);
                    if (paths.empty()) continue;
                    std::ranges::sort(paths);
                    groups[std::move(paths)][space] |= 1u << i;
                }
            }
            // Effect extraction needs the binder and global checks, but no
            // occurrence index, completion items or constant evaluation trace.
            std::map<std::string_view, source_text> library;
            for (const auto& file : mamba::all_library_sources()) library.emplace(file.path, std::make_shared<const std::string>(file.text));
            for (const auto& [paths, modules] : groups) {
                std::vector<mamba::source_revision> sources;
                sources.reserve(paths.size());
                for (const auto path : paths) {
                    const auto& text = library.at(path);
                    sources.push_back({*text, {}, false, "$std", false, text});
                }
                mamba::incremental_compilation snapshot({}, false, mamba::incremental_compilation::purpose::editor);
                (void)snapshot.update(sources);
                const auto& context = snapshot.result();
                if (std::ranges::any_of(context.files, [](const auto& file) {
                    return file.syntax.has_errors() || std::ranges::any_of(file.binding_diagnostics, [](const auto& d) { return d.severity == mamba::diagnostic_severity::error; });
                })) continue;
                for (const auto& [space, mask] : modules) collect_effects(space, mask, context, sources, paths);
            }
        }

        void collect_members(const std::string& uri, std::string_view receiver, json::array items, unsigned mask) {
            if (items.empty()) return;
            for (auto& entry : items) {
                auto& item = entry.as_object();
                item.erase("additionalTextEdits");
            }
            members[uri][{std::string(receiver), json::serialize(items)}] |= mask;
        }

        void collect(mamba::source_target target) {
            const auto mask = 1u << static_cast<unsigned>(target);
            documents sources;
            for (const auto& file : mamba::all_library_sources()) {
                if (!mamba::library_source_enabled(file, target)) continue;
                auto& source = sources[std::string("jvav-stdlib:/") + file.path];
                source.saved = std::make_shared<const std::string>(file.text);
                source.project = "$std";
                source.index_only = true;
            }
            // A consumer outside the library ensures private members stay
            // hidden and every optional import is identified by its namespace.
            constexpr auto consumer = "preview:/consumer.jvav";
            sources[consumer].saved = std::make_shared<const std::string>();
            analysis snapshot(mamba::language_pack{});
            snapshot.update(sources);
            const auto preview = snapshot.files.size() - 1;
            if (snapshot.files[preview].uri != consumer) throw std::logic_error("invalid member preview consumer");
            std::map<std::string, std::vector<std::string>> receivers;
            for (const auto& [name, id] : snapshot.context.constants) {
                const auto* var = std::get_if<mamba::variable_symbol>(&snapshot.context[id].value);
                if (!var || !var->type || !mamba::is_enum_type(*var->type) || name.contains('$')) continue;
                const auto& type = snapshot.context.declarations.definition(*var->type);
                if (snapshot.context.files[type.file_index].scope.name == snapshot.context.files[id.file_index].scope.name)
                    receivers[type.name].emplace_back(mamba::short_name(name));
            }
            std::set<std::string> static_receivers;
            for (std::size_t index = 0; index < preview; ++index) {
                const auto& file = snapshot.files[index];
                collect_constants(snapshot, index);
                auto& entries = signatures[file.uri];
                const auto& unit = snapshot.context.files[index];
                if (static_imports_only(unit)) static_imports[file.uri] |= mask;
                for (const auto& node : unit.syntax.tree.nodes) {
                    if (const auto* enumeration = std::get_if<mamba::enum_declaration>(&node.value)) {
                        const auto owner = std::string(enumeration->name.text(*file.text));
                        for (const auto member : enumeration->members)
                            if (member.length) values.emplace(unit.scope.name, owner + "." + std::string(member.text(*file.text)));
                        const auto& types = snapshot.context.declarations.types;
                        const auto found = types.find(mamba::qualify(unit.scope.name, owner));
                        if (found != types.end()) {
                            json::array items;
                            snapshot.suggest_enum_values(items, found->second);
                            collect_members(file.uri, owner, std::move(items), mask);
                        }
                        continue;
                    }
                    const auto* decl = std::get_if<mamba::function_declaration>(&node.value);
                    if (!decl || !decl->name.length || decl->template_origin || decl->is_lambda) continue;
                    const bool ordinary = decl->evaluation == mamba::evaluation_policy::ordinary;
                    if (ordinary && decl->body()) ordinary_modules.insert(unit.scope.name);
                    // Keep private helpers in the effect graph, but callers
                    // outside this file cannot select them by name.
                    if (decl->contracts.file_private) continue;
                    const bool eligible = ordinary && decl->body() && decl->patterns.empty() &&
                        !decl->deduce_result && decl->constructor == mamba::constructor_kind::none && decl->overloaded_operator == mamba::token_kind::bad_token;
                    const auto name = std::string(decl->name.text(*file.text));
                    if (!decl->owner.length) {
                        const method_key key{unit.scope.name, name};
                        overloads[key].emplace(file.uri, decl->name.offset);
                        if (!ordinary) constant_functions.emplace(file.uri, decl->name.offset);
                        if (eligible) effect_modules[unit.scope.name] |= mask;
                        if (decl->patterns.empty() || !decl->patterns.back().pack) mixed.insert(key);
                        else if (decl->inlining != mamba::inline_policy::none && !decl->unsafe_call &&
                                 decl->parameters.size() == 1 && decl->parameters.front().pack && decl->body()) {
                            effect_modules[unit.scope.name] |= mask;
                            variadic.insert(key);
                        }
                        continue;
                    }
                    const auto owner = decl->owner_name(*file.text);
                    if (decl->is_static) {
                        overloads[{unit.scope.name, owner + "." + name}].emplace(file.uri, decl->name.offset);
                    } else if (decl->extension) {
                        const auto it = receivers.find(mamba::qualify(unit.scope.name, owner));
                        if (it == receivers.end()) continue;
                        for (const auto& receiver : it->second)
                            overloads[{unit.scope.name, receiver + "." + name}].emplace(file.uri, decl->name.offset);
                    } else continue;
                    if (eligible) effect_modules[unit.scope.name] |= mask;
                }
                for (std::size_t i = 0; i < unit.symbols.size(); ++i) {
                    const auto* function = std::get_if<mamba::function_symbol>(&unit.symbols[i].value);
                    if (!function || function->default_inputs) continue;
                    const mamba::symbol_id id{index, i};
                    const auto& fn = snapshot.context.function_syntax(id);
                    if (fn.is_static && fn.owner.length && !fn.template_origin) {
                        if (snapshot.context.declarations.awaited_type(function->return_type) != mamba::type_symbol::error)
                            effect_modules[unit.scope.name] |= mask;
                        const auto owner = fn.owner_name(*file.text);
                        if (static_receivers.insert(mamba::qualify(unit.scope.name, owner)).second) {
                            bool ambiguous = false;
                            const auto type = snapshot.context.declarations.resolve(unit.scope, owner, ambiguous);
                            if (!ambiguous && mamba::is_native_type(type)) {
                                json::array items;
                                // The ordinary dot path also offers functions from
                                // a namespace sharing the static receiver's name.
                                analysis::member_names unavailable;
                                auto caller = snapshot.context.files[preview].scope;
                                caller.imports.push_back(unit.scope.name);
                                const auto space = caller.imported_namespace(owner, ambiguous);
                                snapshot.suggest_namespace_functions(items, caller, owner, space, false, snapshot.import_point(preview), false, unavailable);
                                snapshot.suggest_static_methods(items, type, snapshot.access_scope(preview, {}), true);
                                collect_members(file.uri, owner, std::move(items), mask);
                            }
                        }
                    }
                    // Instantiations and default arguments share the declaration's offset.
                    if (!fn.body() || !fn.name.length || fn.template_origin || fn.is_lambda || !fn.patterns.empty() ||
                        fn.contracts.file_private || fn.constructor != mamba::constructor_kind::none ||
                        fn.overloaded_operator != mamba::token_kind::bad_token) continue;
                    auto dot = fn.owner.length || fn.parameters.empty() ? std::string{} : snapshot.signature(id, analysis::signature_format::dot_call);
                    std::string hover, mathematics, complexity;
                    if (unit.flow_for(function->declaration) && !unit.syntax.has_errors() &&
                        std::ranges::none_of(unit.binding_diagnostics, [](const auto& diagnostic) { return diagnostic.severity == mamba::diagnostic_severity::error; })) {
                        auto facts = mamba::proof::analyze(snapshot.context, id, mamba::proof::detail_level::hover);
                        hover = snapshot.signature(id, analysis::signature_format::hover, &facts);
                        mathematics = std::move(facts.mathematics);
                        if (facts.complexity) complexity = mamba::proof::format_complexity(*facts.complexity, mamba::proof::detail_level::hover);
                    }
                    const bool requires_call = fn.owner.length && !fn.is_static && !fn.extension && fn.accessor_name.empty();
                    entries[{fn.name.offset, std::string(fn.name.text(*file.text)), snapshot.signature(id), std::move(dot), snapshot.requires_unsafe_call(id), requires_call, std::move(hover), std::move(mathematics), std::move(complexity)}] |= mask;
                }
            }
            // Render both locales with the normal completion formatter. Store
            // a second payload only when the documentation actually differs.
            std::vector<std::string> english;
            snapshot.instructions.chinese = false;
            snapshot.visit_library_names([&](std::size_t, const json::object& item, bool, bool, bool) {
                english.push_back(json::serialize(item));
            });
            for (auto& file : snapshot.files) file.completions.clear();
            snapshot.instructions.chinese = true;
            std::size_t next = 0;
            snapshot.visit_library_names([&](std::size_t index, const json::object& item, bool unsafe, bool instruction, bool primitive) {
                auto& original = english.at(next++);
                auto localized = json::serialize(item);
                if (localized == original) localized.clear();
                names[snapshot.files[index].uri][{instruction, std::string(item.at("label").as_string()), std::move(original), std::move(localized), unsafe, primitive, item.at("kind").to_number<unsigned>()}] |= mask;
            });
            if (names.contains(consumer)) throw std::logic_error("unexpected exports from member preview consumer");
            snapshot.index_receivers();
            // A getter on an enum constant has a known result even when the
            // editor has not bound the receiver yet (environment.current_directory.).
            // A call, a borrowed result or a local receiver needs the live binder.
            for (const auto& [key, id] : snapshot.context.functions) {
                const auto& decl = snapshot.context.function_syntax(id);
                if (!decl.extension || !decl.accessor_name.starts_with("$get$") || decl.result_reference != mamba::borrow_kind::none ||
                    !decl.patterns.empty() || decl.template_origin || decl.deduce_result || decl.contracts.file_private || decl.unsafe_call) continue;
                const auto& fn = std::get<mamba::function_symbol>(snapshot.context[id].value);
                if (fn.mutable_receiver || fn.atomic_receiver || fn.default_inputs) continue;
                if (mamba::is_native_type(fn.return_type)) {
                    const auto& record = snapshot.context.declarations.native_definition(fn.return_type);
                    if (snapshot.context.files[record.file_index].record_arguments.contains(fn.return_type)) continue;
                } else if (!mamba::is_enum_type(fn.return_type)) continue;
                const auto& file = snapshot.files[id.file_index];
                const auto& space = snapshot.context.files[id.file_index].scope.name;
                const auto it = receivers.find(mamba::qualify(space, decl.owner_name(*file.text)));
                if (it == receivers.end()) continue;
                const analysis::receiver_argument result{fn.return_type, {}, analysis::receiver_storage::temporary, {}, true};
                for (const auto& receiver : it->second)
                    collect_members(file.uri, receiver + "." + std::string(decl.name.text(*file.text)), snapshot.member_completions(preview, result), mask);
            }
            // Namespace constants such as environment and log are enum
            // receivers. Their generic extension checks are just as reusable
            // as those for built-in types.
            for (const auto& [name, id] : snapshot.context.constants) {
                const auto* var = std::get_if<mamba::variable_symbol>(&snapshot.context[id].value);
                if (!var || !var->type || !mamba::is_enum_type(*var->type)) continue;
                auto receiver = snapshot.symbol_receiver(snapshot.context.files[id.file_index], snapshot.context[id]);
                receiver.safe_context = true;
                if (!name.contains('$')) collect_members(snapshot.files[id.file_index].uri, mamba::short_name(name), snapshot.member_completions(preview, receiver), mask);
                const auto key = snapshot.receiver_key(*var->type, {});
                if (key.empty() || (exclusions[{key, {}}] & mask)) continue;
                exclusions[{key, {}}] |= mask;
                for (const auto& excluded : snapshot.excluded_members(id.file_index, *var->type, {}))
                    exclusions[{key, excluded}] |= mask;
            }
            for (const auto& builtin : mamba::builtin_types) {
                const auto key = snapshot.receiver_key(builtin.type, {});
                if (key.empty() || key != builtin.name) continue;
                // An empty function marks receivers with no rejected templates.
                exclusions[{key, {}}] |= mask;
                for (const auto& name : snapshot.excluded_members(0, builtin.type, {}))
                    exclusions[{key, name}] |= mask;
            }
        }
    };
}

namespace {
    std::string literal(std::string_view text) {
        std::string result = "\"";
        for (char c : text) {
            if (c == '\n') result += "\\n";
            else if (c == '\r') result += "\\r";
            else {
                if (c == '"' || c == '\\') result += '\\';
                result += c;
            }
        }
        return result + "\"";
    }
}

int main(int argc, char** argv) try {
    if (argc != 2) return 1;
    jvav::library_index_builder index;
    for (unsigned i = 0; i < mamba::source_target_count; ++i)
        index.collect(static_cast<mamba::source_target>(i));
    index.collect_effects();
    std::ofstream output;
    output.exceptions(std::ios::failbit | std::ios::badbit);
    output.open(argv[1], std::ios::binary);
    output << "static const library_signature signatures[] = {\n";
    for (const auto& [uri, entries] : index.signatures) {
        for (const auto& [key, targets] : entries) {
            const auto& [offset, name, compact, dot, unsafe, requires_call, hover, mathematics, complexity] = key;
            output << "    {" << offset << ", " << targets << ", " << literal(name) << ", " << literal(compact) << ", " << literal(dot) << ", " << unsafe << ", " << requires_call
                   << ", " << literal(hover) << ", " << literal(mathematics) << ", " << literal(complexity) << "},\n";
        }
    }
    output << "};\nstatic const library_exclusion exclusions[] = {\n";
    for (const auto& [key, targets] : index.exclusions)
        output << "    {" << literal(key.first) << ", " << literal(key.second) << ", " << targets << "},\n";
    index.order_constants();
    output << "};\nstatic const library_constant constants[] = {\n";
    for (const auto& [uri, entries] : index.constants)
        for (const auto& entry : entries)
            output << "    {" << entry.offset << ", " << entry.length << ", " << entry.name_length << ", " << entry.detail_length << ", " << entry.path_order << ", " << entry.label_order << "},\n";
    output << "};\nstatic const library_name names[] = {\n";
    std::string labels, items;
    for (const auto& [uri, entries] : index.names) {
        for (const auto& [key, targets] : entries) {
            const auto& [instruction, label, item, localized, unsafe, primitive, kind] = key;
            output << "    {" << labels.size() << ", " << label.size() << ", " << items.size() << ", "
                   << items.size() + item.size() << ", " << items.size() + item.size() + localized.size() << ", " << targets << ", " << unsafe << ", " << instruction << ", " << primitive << ", " << kind << "},\n";
            labels += label;
            items += item;
            items += localized;
        }
    }
    output << "};\n";
    auto emit = [&](std::string_view name, std::string_view text) {
        output << "static constexpr char " << name << "[] =\n";
        while (!text.empty()) {
            auto count = std::min<std::size_t>(text.size(), 8192);
            while (count < text.size() && (text[count] & 0xc0) == 0x80) --count;
            output << literal(text.substr(0, count)) << '\n';
            text.remove_prefix(count);
        }
        output << ";\n";
    };
    emit("labels", labels);
    emit("items", items);
    std::map<std::string, std::shared_ptr<const jvav::source_index>> sources;
    for (const auto& file : mamba::all_library_sources()) sources.emplace(std::string("jvav-stdlib:/") + file.path, jvav::index_source(file.text));
    output << "static constexpr std::string_view paths[] = {\n";
    for (const auto& [uri, flags] : sources) {
        for (const auto& path : flags->scope.imports) output << "    " << literal(path) << ",\n";
        for (const auto& path : flags->qualified_namespaces) output << "    " << literal(path) << ",\n";
        for (const auto& path : flags->rooted_modules) output << "    " << literal(path) << ",\n";
    }
    // Variadic templates bind their requested bodies in the editor. Their
    // helpers must agree on every platform providing the entire module, even
    // when a helper's own file is available on additional platforms.
    std::map<std::string, unsigned> variadic_targets;
    for (const auto& key : index.variadic) {
        const auto& space = key.first;
        if (index.mixed.contains(key) || variadic_targets.contains(space)) continue;
        unsigned common = index.effect_modules.at(space);
        for (const auto& [uri, file] : sources)
            if (file->scope.name == space) common &= file->targets;
        if (common && (index.checked_modules[space] & common) == common) variadic_targets.emplace(space, common);
    }
    auto available_effect = [&](const std::string& uri, unsigned mask) {
        const auto& file = *sources.at(uri);
        if (mask == file.targets) return true;
        const auto it = variadic_targets.find(file.scope.name);
        return it != variadic_targets.end() && (mask & it->second) == it->second;
    };
    std::map<jvav::library_index_builder::exceptions, std::size_t> groups;
    std::map<std::string, std::size_t> counts;
    std::set<jvav::library_index_builder::location> emitted;
    std::size_t position = 0;
    output << "};\nstatic constexpr mamba::indexed_exception exceptions[] = {\n";
    for (const auto& [uri, rows] : index.effects) {
        for (const auto& [entry, mask] : rows) {
            if (!available_effect(uri, mask) || !groups.try_emplace(entry.raises, position).second) continue;
            for (const auto& [type, ordinal] : entry.raises) {
                output << "    {" << literal(type) << ", " << ordinal << "},\n";
                ++position;
            }
        }
    }
    output << "};\nstatic const mamba::indexed_effects effects[] = {\n";
    for (const auto& [uri, rows] : index.effects) {
        for (const auto& [entry, mask] : rows) {
            if (!available_effect(uri, mask)) continue;
            output << "    {" << entry.offset << ", " << literal(entry.name) << ", std::span(exceptions).subspan("
                   << groups.at(entry.raises) << ", " << entry.raises.size() << "), " << entry.pure << ", " << entry.noalloc << ", " << entry.isolated << "},\n";
            if (mask == sources.at(uri)->targets) emitted.emplace(uri, entry.offset);
            ++counts[uri];
        }
    }
    output << "};\nstatic constexpr summarized_call calls[] = {\n";
    // A spelling alone cannot select an overload or one of the possible
    // coroutine producers. Require a complete, target-independent group.
    std::set<jvav::library_index_builder::method_key> calls;
    for (const auto& key : index.values)
        if (!index.overloads.contains(key)) calls.insert(key);
    // Mamba binds constexpr bodies even in a declaration provider. This
    // covers self-contained arithmetic modules without reducing their checks.
    for (const auto& [uri, source] : sources)
        if (!source->scope.imports.empty() || !source->rooted_modules.empty() || source->default_hash)
            index.ordinary_modules.insert(source->scope.name);
    auto available = [&](const auto& id) { return emitted.contains(id); };
    for (const auto& [key, declarations] : index.overloads) {
        const auto& [space, path] = key;
        if (!index.ordinary_modules.contains(space) && std::ranges::all_of(declarations, [&](const auto& id) { return index.constant_functions.contains(id); })) {
            calls.insert(key);
            continue;
        }
        if (!std::ranges::all_of(declarations, available) || !std::ranges::all_of(index.coroutines[space], available)) continue;
        calls.insert(key);
        if (declarations.size() != 1) continue;
        const auto& id = *declarations.begin();
        if (const auto it = index.fields.find(id); it != index.fields.end())
            for (const auto& [name, mask] : it->second)
                if (mask == sources.at(id.first)->targets) calls.emplace(space, path + "." + name);
    }
    for (const auto& key : index.variadic)
        if (!index.mixed.contains(key) && variadic_targets.contains(key.first)) calls.insert(key);
    for (const auto& [space, path] : calls)
        output << "    {" << literal(space) << ", " << literal(path) << "},\n";
    output << "};\nstatic const library_members receivers[] = {\n";
    for (const auto& [uri, pages] : index.members)
        for (const auto& [entry, mask] : pages)
            output << "    {" << literal(entry.first) << ", " << literal(entry.second) << ", " << mask << "},\n";
    output << "};\nstatic const library_entry catalog[] = {\n";
    std::size_t first = 0, constant = 0, name = 0, path = 0, effect = 0, member = 0;
    for (const auto& [uri, entries] : index.signatures) {
        const auto& flags = sources.at(uri);
        output << "    {" << literal(uri) << ", " << first << ", " << entries.size() << ", "
               << constant << ", " << index.constants[uri].size() << ", " << flags->entry_point << ", " << flags->declares_types << ", " << flags->extensions << ", " << flags->open_receiver << ", " << index.static_imports[uri] << ", " << name << ", " << index.names[uri].size() << ", "
               << literal(flags->scope.name) << ", " << path << ", " << flags->scope.imports.size() << ", " << flags->qualified_namespaces.size() << ", " << flags->rooted_modules.size() << ", " << flags->default_hash << ", " << effect << ", " << counts[uri] << ", " << member << ", " << index.members[uri].size() << "},\n";
        member += index.members[uri].size();
        effect += counts[uri];
        path += flags->scope.imports.size() + flags->qualified_namespaces.size() + flags->rooted_modules.size();
        first += entries.size();
        constant += index.constants[uri].size();
        name += index.names[uri].size();
    }
    output << "};\n";
    output.close();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
