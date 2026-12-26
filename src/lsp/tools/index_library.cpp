#include <analysis.h>
#include <code_analysis/lexer/lexer.h>
#include <code_analysis/standard_library.h>

#include <fstream>
#include <iostream>
#include <map>
#include <tuple>
#include <unordered_map>

namespace jvav {
    // Only derived display text and constraint results escape the compilation.
    // Identical records across targets share one row with a target mask.
    struct library_index_builder {
        using signature = std::tuple<std::size_t, std::string, std::string, std::string, bool, std::string, std::string, std::string>;
        std::map<std::string, std::map<signature, unsigned>> signatures;
        using completion = std::tuple<bool, std::string, std::string, std::string, bool, unsigned>;
        std::map<std::string, std::map<completion, unsigned>> names;
        std::map<std::string, unsigned> static_imports;
        std::map<std::pair<std::string, std::string>, unsigned> exclusions;

        std::map<std::string, std::vector<library_constant>> constants;
        std::unordered_map<std::string_view, unsigned> occurrences;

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
                entries.push_back({static_cast<unsigned>(span.offset), static_cast<unsigned>(span.length), static_cast<unsigned>(symbol.name.size()), static_cast<unsigned>(detail.size())});
            }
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

        void collect(mamba::source_target target) {
            const auto mask = 1u << static_cast<unsigned>(target);
            documents sources;
            for (const auto& file : mamba::all_library_sources()) {
                if (!mamba::source_enabled(file.text, target)) continue;
                auto& source = sources[std::string("jvav-stdlib:/") + file.path];
                source.saved = std::make_shared<const std::string>(file.text);
                source.project = "$std";
                source.index_only = true;
            }
            analysis snapshot(mamba::language_pack{});
            snapshot.update(sources);
            for (std::size_t index = 0; index < snapshot.files.size(); ++index) {
                const auto& file = snapshot.files[index];
                collect_constants(snapshot, index);
                auto& entries = signatures[file.uri];
                const auto& unit = snapshot.context.files[index];
                if (static_imports_only(unit)) static_imports[file.uri] |= mask;
                for (std::size_t i = 0; i < unit.symbols.size(); ++i) {
                    const auto* function = std::get_if<mamba::function_symbol>(&unit.symbols[i].value);
                    if (!function || function->default_inputs) continue;
                    const mamba::symbol_id id{index, i};
                    const auto& fn = snapshot.context.function_syntax(id);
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
                    entries[{fn.name.offset, std::string(fn.name.text(*file.text)), snapshot.signature(id), std::move(dot), snapshot.requires_unsafe_call(id), std::move(hover), std::move(mathematics), std::move(complexity)}] |= mask;
                }
            }
            // Render both locales with the normal completion formatter. Store
            // a second payload only when the documentation actually differs.
            std::vector<std::string> english;
            snapshot.instructions.chinese = false;
            snapshot.visit_library_names([&](std::size_t, const json::object& item, bool, bool) {
                english.push_back(json::serialize(item));
            });
            for (auto& file : snapshot.files) file.completions.clear();
            snapshot.instructions.chinese = true;
            std::size_t next = 0;
            snapshot.visit_library_names([&](std::size_t index, const json::object& item, bool unsafe, bool instruction) {
                auto& original = english.at(next++);
                auto localized = json::serialize(item);
                if (localized == original) localized.clear();
                names[snapshot.files[index].uri][{instruction, std::string(item.at("label").as_string()), std::move(original), std::move(localized), unsafe, item.at("kind").to_number<unsigned>()}] |= mask;
            });
            snapshot.index_receivers();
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
    for (unsigned i = 0; i <= static_cast<unsigned>(mamba::source_target::vulkan); ++i)
        index.collect(static_cast<mamba::source_target>(i));
    std::ofstream output;
    output.exceptions(std::ios::failbit | std::ios::badbit);
    output.open(argv[1], std::ios::binary);
    output << "static const library_signature signatures[] = {\n";
    for (const auto& [uri, entries] : index.signatures) {
        for (const auto& [key, targets] : entries) {
            const auto& [offset, name, compact, dot, unsafe, hover, mathematics, complexity] = key;
            output << "    {" << offset << ", " << targets << ", " << literal(name) << ", " << literal(compact) << ", " << literal(dot) << ", " << unsafe
                   << ", " << literal(hover) << ", " << literal(mathematics) << ", " << literal(complexity) << "},\n";
        }
    }
    output << "};\nstatic const library_exclusion exclusions[] = {\n";
    for (const auto& [key, targets] : index.exclusions)
        output << "    {" << literal(key.first) << ", " << literal(key.second) << ", " << targets << "},\n";
    output << "};\nstatic const library_constant constants[] = {\n";
    for (const auto& [uri, entries] : index.constants)
        for (const auto& entry : entries)
            output << "    {" << entry.offset << ", " << entry.length << ", " << entry.name_length << ", " << entry.detail_length << "},\n";
    output << "};\nstatic const library_name names[] = {\n";
    std::string labels, items;
    for (const auto& [uri, entries] : index.names) {
        for (const auto& [key, targets] : entries) {
            const auto& [instruction, label, item, localized, unsafe, kind] = key;
            output << "    {" << labels.size() << ", " << label.size() << ", " << items.size() << ", "
                   << items.size() + item.size() << ", " << items.size() + item.size() + localized.size() << ", " << targets << ", " << unsafe << ", " << instruction << ", " << kind << "},\n";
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
    }
    output << "};\nstatic const library_entry catalog[] = {\n";
    std::size_t first = 0, constant = 0, name = 0, path = 0;
    for (const auto& [uri, entries] : index.signatures) {
        const auto& flags = sources.at(uri);
        output << "    {" << literal(uri) << ", " << first << ", " << entries.size() << ", "
               << constant << ", " << index.constants[uri].size() << ", " << flags->entry_point << ", " << flags->declares_types << ", " << flags->extensions << ", " << flags->open_receiver << ", " << index.static_imports[uri] << ", " << name << ", " << index.names[uri].size() << ", "
               << literal(flags->scope.name) << ", " << path << ", " << flags->scope.imports.size() << ", " << flags->qualified_namespaces.size() << ", " << flags->default_hash << "},\n";
        path += flags->scope.imports.size() + flags->qualified_namespaces.size();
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
