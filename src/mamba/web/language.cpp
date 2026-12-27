#include "language.h"

#include <analysis.h>
#include <conditions.h>
#include <code_analysis/standard_library.h>
#include <messages.h>

#include <array>
#include <memory>
#include <set>

namespace jvav {
    namespace {
        constexpr auto target = mamba::source_target::wasm;

        document library_document(const mamba::library_source& file, bool index_only) {
            document provider;
            provider.saved = std::make_shared<const std::string>(file.text);
            provider.project = "$std";
            provider.index_only = index_only;
            return provider;
        }

        // Keep auto-imports for the playground examples available even in
        // an empty file. Other namespaces bind on demand after an import.
        documents example_providers() {
            documents providers;
            const std::array<std::string_view, 1> imports{ "import std.io\nimport std.math\n" };
            for (const auto& file : mamba::standard_library_for(imports, {}, target))
                providers.emplace(std::string("jvav-stdlib:/") + file.path, library_document(file, true));
            return providers;
        }

        json::object browser_capabilities() {
            auto available = analysis::capabilities();
            json::object result;
            // The browser owns one editable document. There is no project
            // loader, command host, persisted token history or filesystem.
            for (const auto name : {
                "positionEncoding", "textDocumentSync", "completionProvider", "hoverProvider",
                "signatureHelpProvider", "inlayHintProvider", "semanticTokensProvider",
                "documentFormattingProvider", "documentRangeFormattingProvider", "foldingRangeProvider",
                "selectionRangeProvider", "documentHighlightProvider", "documentSymbolProvider",
                "definitionProvider", "referencesProvider", "codeActionProvider"
            }) result[name] = std::move(available.at(name));
            result.at("semanticTokensProvider").as_object()["full"] = true;
            return { { "capabilities", std::move(result) } };
        }

        class workspace {
        public:
            json::value request(std::string_view method, const json::value& params) {
                if (method == "initialize") return browser_capabilities();
                if (method == "jvav/locale") {
                    snapshot.reset();
                    language = *mamba::language_pack::for_locale(params.at("language").as_string());
                    dirty = true;
                    return nullptr;
                }
                if (method == "textDocument/didOpen") {
                    const auto& file = params.at("textDocument");
                    uri = std::string_view(file.at("uri").as_string());
                    text = std::string_view(file.at("text").as_string());
                    dirty = true;
                    return nullptr;
                }
                if (method == "textDocument/didChange") {
                    analysis::apply_changes(text, params.at("contentChanges").as_array());
                    dirty = true;
                    return nullptr;
                }
                if (text.size() > 256 * 1024) {
                    if (method != "textDocument/diagnostic") return nullptr;
                    const json::object start{ { "line", 0 }, { "character", 0 } };
                    return json::array{ json::object{
                        { "range", json::object{ { "start", start }, { "end", start } } },
                        { "severity", 1 }, { "source", "Mamba" },
                        { "message", chinese() ? "在线编译器最多接受 256 KiB 源码。" : "The playground accepts up to 256 KiB of source." }
                    } };
                }
                if (dirty) update();
                if (method == "textDocument/diagnostic") {
                    // file:///main.jvav sorts before the jvav-stdlib: providers.
                    auto issues = snapshot->diagnostics(0);
                    conditions->diagnostics(issues, text);
                    return issues;
                }
                if (method == "textDocument/completion") {
                    if (auto items = conditions->complete(text, params.at("position"))) return std::move(*items);
                }
                auto result = snapshot->request(method, params);
                if (method == "textDocument/codeAction" && result.is_array())
                    conditions->quick_fixes(result.as_array(), params, text, chinese());
                return result;
            }

        private:
            std::string uri, text;
            mamba::language_pack language;
            std::unique_ptr<analysis> snapshot;
            std::optional<condition_view> conditions;
            bool dirty = true;

            bool chinese() const {
                return std::string_view(language(mamba::msg::diagnostic_language)) == "zh";
            }

            void update() {
                if (!snapshot) {
                    snapshot = std::make_unique<analysis>(language);
                    std::set<std::string, std::less<>> namespaces;
                    for (const auto& file : mamba::all_library_sources()) {
                        if (!mamba::library_source_enabled(file, target)) continue;
                        auto name = mamba::source_namespace(file.text);
                        if (!name.empty()) namespaces.insert(std::move(name));
                    }
                    snapshot->set_completion_namespaces(std::move(namespaces));
                }

                static const auto examples = example_providers();
                auto inputs = examples;
                auto& main = inputs[uri];
                main.saved = std::make_shared<const std::string>(text);
                conditions.emplace(text, mamba::definitions{}, "wasm", false, language);
                if (!mamba::source_enabled(text, target)) main.selected = std::make_shared<const std::string>();
                else if (auto& masked = conditions->selection.masked) main.selected = std::make_shared<const std::string>(*masked);

                const auto selected = main.text();
                const auto parts = split_sources(*selected);
                std::vector<std::string_view> sources;
                for (const auto& part : parts) {
                    const auto key = sources.empty() ? uri : uri + ".part" + std::to_string(sources.size());
                    if (parts.size() > 1) inputs[key].selected = inputs[key].saved = std::make_shared<const std::string>(part.text);
                    sources.push_back(part.text);
                }
                if (const auto provided = mamba::source_namespace(sources.front()); !provided.empty()) {
                    std::erase_if(inputs, [&](const auto& item) {
                        return item.first != uri && mamba::source_namespace(*item.second.text()) == provided;
                    });
                }
                for (const auto& file : mamba::standard_library_for(sources, {}, target)) {
                    const auto key = std::string("jvav-stdlib:/") + file.path;
                    auto [it, added] = inputs.try_emplace(key);
                    if (added) it->second = library_document(file, false);
                    else it->second.index_only = false;
                }
                snapshot->update(inputs, uri);
                dirty = false;
            }
        };
    }

    std::string language_request(std::string_view message) {
        static workspace editor;
        const auto request = json::parse(message);
        return json::serialize(editor.request(request.at("method").as_string(), request.at("params")));
    }
}
