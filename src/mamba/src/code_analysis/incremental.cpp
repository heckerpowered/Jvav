#include <code_analysis/incremental.h>

#include <code_analysis/parser/parse_members.h>
#include <code_analysis/binding/file_binding.h>

#include <algorithm>
#include <unordered_set>
#include <utility>

namespace mamba {
    namespace {
        struct dependencies {
            std::vector<symbol_id> functions;
            std::vector<std::string> external_calls;
            std::size_t diagnostics_before_purity = 0;

            bool affected_by(const compilation_context& context, const std::unordered_set<std::string>& names) const {
                // A new declaration can resolve a missing call or turn a
                // previously unique declaration into a duplicate.
                for (const auto& name : external_calls) {
                    if (names.contains(name)) return true;
                }
                for (const auto id : functions) {
                    if (names.contains(context[id].name)) return true;
                }
                return false;
            }
        };

        // Callers retain symbol IDs. Even with an identical signature, adding
        // a local earlier in the defining file can change the function's ID.
        struct signature {
            symbol_id id;
            type_symbol result;
            std::vector<type_symbol> parameters;

            bool operator==(const signature&) const = default;
        };

        struct exports {
            std::unordered_map<std::string, std::vector<signature>> declarations;

            void collect(const compilation_context& context, std::span<const symbol_id> functions) {
                for (const auto id : functions) {
                    const auto& item = context[id];
                    const auto& function = std::get<function_symbol>(item.value);
                    signature entry{ id, function.return_type, {} };
                    for (const auto parameter : function.parameters) {
                        entry.parameters.push_back(std::get<parameter_symbol>(context[parameter].value).type);
                    }
                    declarations[item.name].push_back(std::move(entry));
                }
            }

            std::unordered_set<std::string> changes_from(const exports& old) const {
                std::unordered_set<std::string> names;
                for (const auto& [name, before] : old.declarations) {
                    const auto after = declarations.find(name);
                    if (after == declarations.end() || after->second != before) names.insert(name);
                }
                for (const auto& [name, after] : declarations) {
                    if (!old.declarations.contains(name)) names.insert(name);
                }
                return names;
            }
        };
    } // namespace

    struct incremental_compilation::cache {
        std::vector<dependencies> files;
        std::vector<detail::file_effects> effects;
    };

    incremental_compilation::incremental_compilation(language_pack language) :
        previous(std::make_unique<cache>()), language(std::move(language)) {}

    incremental_compilation::~incremental_compilation() = default;

    std::vector<std::size_t> incremental_compilation::update(std::span<const source_revision> sources) {
        exports before;
        std::vector<compilation_unit_result> next(sources.size());
        std::vector<std::size_t> changed;
        std::vector<std::string_view> texts;
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            if (i >= sources.size() || sources[i].previous_index != i) {
                before.collect(context, previous->files[i].functions);
            }
        }

        // Only syntax survives a move. All symbol IDs embed the file index.
        for (std::size_t i = 0; i < sources.size(); ++i) {
            const auto old = sources[i].previous_index;
            if (!old) {
                changed.push_back(i);
                texts.push_back(sources[i].text);
                next[i].syntax.language = language;
            } else if (*old == i) {
                next[i] = std::move(context.files[i]);
                next[i].binding_diagnostics.resize(previous->files[i].diagnostics_before_purity);
            } else {
                next[i].syntax = std::move(context.files.at(*old).syntax);
            }
        }
        context.files = std::move(next);
        context.functions.clear();
        previous->files.resize(sources.size());
        previous->effects.resize(sources.size());

        std::vector<std::optional<detail::file_binding>> bindings(sources.size());
        auto start_binding = [&](std::size_t i) -> detail::file_binding& {
            auto& effects = previous->effects[i];
            effects = {};
            return bindings[i].emplace(detail::file_semantics{ context, context.files[i], sources[i].text }, effects);
        };
        for (const auto i : changed) start_binding(i);
        if (!texts.empty()) {
            auto bind = [&](std::size_t slot, node_id member, std::span<const syntax_node> nodes) {
                const auto i = changed[slot];
                bindings[i]->bind_member(i, member, nodes);
            };
            auto parsed = detail::parse_members(texts, {}, bind, language);
            for (std::size_t slot = 0; slot < changed.size(); ++slot) {
                context.files[changed[slot]].syntax = std::move(parsed[slot]);
            }
        }

        auto rebind = [&](std::size_t i) {
            auto& file = context.files[i];
            auto syntax = std::move(file.syntax);
            file = {};
            file.syntax = std::move(syntax);
            auto& binding = start_binding(i);
            const auto& tree = file.syntax.tree;
            for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                binding.bind_member(i, member, tree.nodes);
            }
        };

        exports after;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            if (sources[i].previous_index == i) continue;
            if (!bindings[i]) rebind(i);
            after.collect(context, bindings[i]->functions);
        }
        const auto names = after.changes_from(before);
        std::vector<std::size_t> rebound;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            auto& cached = previous->files[i];
            if (!bindings[i] && !names.empty() && cached.affected_by(context, names)) rebind(i);
            if (bindings[i]) {
                rebound.push_back(i);
                cached.functions = std::move(bindings[i]->functions);
                cached.external_calls.clear();
                for (const auto& [name, calls] : bindings[i]->pending_calls) {
                    cached.external_calls.emplace_back(name);
                }
            }
            detail::publish_functions(context, cached.functions, bindings[i].has_value());
        }

        // Signatures are explicit, so rebinding a caller cannot change its
        // exports. Effects, however, can propagate through arbitrarily many calls.
        for (const auto i : rebound) {
            bindings[i]->finish();
            previous->files[i].diagnostics_before_purity = context.files[i].binding_diagnostics.size();
        }
        detail::check_purity(context, previous->effects);
        return rebound;
    }
} // namespace mamba
