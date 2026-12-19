#include <instructions.h>

#include <string>

namespace jvav {
    namespace {
        struct reference {
            std::string_view label;
            std::string_view name;
            std::string_view documentation;
            std::string_view alias;
        };

        constexpr reference catalog[] = {
#include "instructions.inc"
        };
    } // namespace

    boost::json::value instruction_completions(std::string_view prefix) {
        namespace json = boost::json;
        json::array items;
        if (std::string_view("__fence").starts_with(prefix)) {
            items.push_back(json::object{ { "label", "__fence" }, { "kind", 3 }, { "detail", "Thread fence (five-member enum)" } });
        }

        // Ask the client to refresh the list while narrowing a large catalog.
        constexpr std::size_t limit = 128;
        if (prefix == "__") {
            for (auto target : { "__aarch64_", "__x86_64_", "__jvm_", "__msil_" }) {
                items.push_back(json::object{ { "label", target }, { "kind", 9 }, { "detail", "Instruction reference" } });
            }
        } else {
            const auto query = prefix.substr(2);
            for (const auto& entry : catalog) {
                const auto marker = entry.name.find(' ');
                const auto target = entry.name.substr(0, marker);
                const auto mnemonic = entry.label.substr(target.size() + 3);
                auto search = query;
                if (query.starts_with(target) && query.size() > target.size() && query[target.size()] == '_') {
                    search.remove_prefix(target.size() + 1);
                }
                const bool alias = !search.empty() && entry.alias.starts_with(search);
                if (!entry.label.starts_with(prefix) && !mnemonic.starts_with(query) && !alias) continue;
                auto filter = std::string(prefix);
                if (alias && !mnemonic.starts_with(search)) filter += entry.alias.substr(search.size());
                else if (mnemonic.starts_with(query)) filter += mnemonic.substr(query.size());
                else filter = entry.label;

                items.push_back(json::object{
                    { "label", entry.label }, { "kind", 1 }, { "filterText", filter },
                    { "detail", std::string(entry.name) + " (reference only)" },
                    { "documentation", entry.documentation }
                });
                if (items.size() == limit) break;
            }
        }
        return json::object{ { "isIncomplete", true }, { "items", std::move(items) } };
    }
} // namespace jvav
