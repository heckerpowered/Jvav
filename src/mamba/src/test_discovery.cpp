#include "test_discovery.h"

#include <code_analysis/binding/operations.h>
#include <code_generation/source_error.h>
#include <messages.h>
#include <boost/json/object.hpp>
#include <map>
#include <unordered_map>

namespace mamba {
    test_suite discover_tests(const compilation_context& compilation, std::span<const std::string_view> sources, std::size_t first, std::size_t end) {
        test_suite result;
        for (auto index = first; index < end; ++index) {
            const auto& file = compilation.files[index];
            if (file.annotations.empty()) continue;
            const auto& tree = file.syntax.tree;
            const auto& language = file.syntax.language;
            const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
            std::unordered_map<std::size_t, node_id> functions;
            for (auto node : members) {
                if (node.index >= tree.root.index) continue;
                const auto* fn = std::get_if<function_declaration>(&tree[node].value);
                if (fn && !fn->template_origin) functions.emplace(fn->name.offset, node);
            }
            // Include non-function subjects so a misplaced marker cannot silently
            // remove a test. Multiple annotations share a single declaration.
            std::map<std::size_t, source_span> subjects;
            for (const auto& use : tree.annotations) subjects.emplace(use.subject.offset, use.subject);
            for (const auto& [offset, subject] : subjects) {
                const auto group = file.annotations.find(offset);
                if (group == file.annotations.end()) continue;
                bool test = false;
                boost::json::object item;
                for (const auto& annotation : group->second) {
                    const auto& type = compilation.declarations.native_definition(annotation.type);
                    // User-defined annotations with the same short names have no testing semantics.
                    if (compilation.module(type.file_index) != "$std") continue;
                    const auto marker = detail::model(compilation, type, "test_marker");
                    if (marker == "test") test = true;
                    if (marker == "ignore")
                        item["ignore"] = *std::get<constant_string>(annotation.arguments->elements.at(0));
                    if (marker == "timeout") {
                        const auto ms = std::get<std::int32_t>(annotation.arguments->elements.at(0));
                        if (ms <= 0) throw source_error(index, subject, language(msg::test_timeout));
                        item["timeout"] = ms;
                    }
                }
                if (!test) {
                    if (!item.empty()) throw source_error(index, subject, language(msg::test_marker));
                    continue;
                }
                const auto found = functions.find(offset);
                if (found == functions.end()) throw source_error(index, subject, language(msg::test_signature));
                const auto node = found->second;
                const auto& fn = std::get<function_declaration>(tree[node].value);
                const auto id = file.symbol_for(node);
                if (!id || fn.owner.length || fn.extension || !fn.parameters.empty() || !fn.patterns.empty() ||
                    (file.scope.name.empty() && fn.name.text(sources[index]) == "main") ||
                    !fn.machine_target.empty() || fn.external() || fn.unsafe_call || fn.naked ||
                    fn.evaluation == evaluation_policy::immediate || fn.overloaded_operator != token_kind::bad_token ||
                    std::get<function_symbol>(compilation[*id].value).return_type != type_symbol::void_type)
                    throw source_error(index, fn.name, language(msg::test_signature));
                auto name = file.scope.name;
                if (!name.empty()) name += '.';
                name += fn.name.text(sources[index]);
                item["name"] = name;
                result.functions.push_back(*id);
                result.manifest.push_back(std::move(item));
            }
        }
        return result;
    }
}
