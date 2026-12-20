#include <analysis.h>
#include <code_analysis/lexer/lexer.h>
#include <code_analysis/standard_library.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <iostream>
#include <set>
#include <stdexcept>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace jvav {
    namespace {
        // Content-Length counts UTF-8 bytes. stdout is reserved for JSON-RPC.
        std::optional<std::string> read_packet() {
            std::optional<std::size_t> length;
            std::string header;
            while (std::getline(std::cin, header)) {
                if (header.ends_with('\r')) header.pop_back();
                if (header.empty()) break;
                constexpr std::string_view prefix = "Content-Length:";
                if (!header.starts_with(prefix)) continue;
                const auto start = header.find_first_not_of(" \t", prefix.size());
                if (start == std::string::npos) throw std::runtime_error("Missing Content-Length");
                const auto end = header.data() + header.size();
                const auto [next, error] = std::from_chars(header.data() + start, end, length.emplace());
                if (error != std::errc{} || next != end) throw std::runtime_error("Invalid Content-Length");
            }
            if (!std::cin) return std::nullopt;
            if (!length) throw std::runtime_error("Missing Content-Length");
            std::string bytes(*length, '\0');
            if (!std::cin.read(bytes.data(), bytes.size())) throw std::runtime_error("Truncated message");
            return bytes;
        }

        void send(json::object packet) {
            packet["jsonrpc"] = "2.0";
            const auto bytes = json::serialize(packet);
            std::cout << "Content-Length: " << bytes.size() << "\r\n\r\n" << bytes << std::flush;
        }

        void fail(const json::value& id, int code, std::string_view message) {
            send({ { "id", id }, { "error", json::object{ { "code", code }, { "message", message } } } });
        }

        void publish(std::string_view uri, json::array diagnostics, std::optional<std::int64_t> version = {}) {
            json::object params{ { "uri", uri }, { "diagnostics", std::move(diagnostics) } };
            if (version) params["version"] = *version;
            send({ { "method", "textDocument/publishDiagnostics" }, { "params", std::move(params) } });
        }

        std::string string_from(const json::value& value) {
            return std::string(std::string_view(value.as_string()));
        }

        mamba::language_pack diagnostic_language(const json::object& request) {
            auto language = mamba::language_pack::from_environment();
            if (const auto* params = request.if_contains("params"); params && params->is_object()) {
                const auto* locale = params->as_object().if_contains("locale");
                if (locale && locale->is_string()) {
                    language = mamba::language_pack::for_locale(string_from(*locale)).value_or(language);
                }
            }
            const auto* path = std::getenv("MAMBA_LANGUAGE_PACK");
            if (path && *path) {
                try {
                    return language.load(path);
                } catch (const std::exception& error) {
                    std::cerr << "lsp: " << error.what() << '\n';
                }
            }
            return language;
        }

        // Use the lexer so comments, strings and methods cannot split a project.
        void index_source(document& input) {
            const auto& text = *input.text();
            input.declared_namespace = mamba::source_namespace(text);
            input.entry_point = input.declared_namespace.empty() && text.contains("main") &&
                std::visit([&](const auto& tokens) {
                    using enum mamba::token_kind;
                    std::size_t depth = 0;
                    for (std::size_t i = 0; i + 1 < tokens.kinds.size(); ++i) {
                        const auto kind = tokens.kinds[i];
                        if (kind == open_brace) ++depth;
                        if (kind == close_brace && depth) --depth;
                        if (!depth && kind == function_keyword && tokens.kinds[i + 1] == identifier &&
                            std::string_view(text).substr(tokens.starts[i + 1], tokens.lengths[i + 1]) == "main") return true;
                    }
                    return false;
                }, mamba::lex({ 0, text }));
        }

        std::string parent_uri(const std::string& uri) {
            return uri.substr(0, uri.rfind('/'));
        }

        bool contains_uri(std::string_view root, std::string_view uri) {
            return uri.starts_with(root) && (root.size() == uri.size() || root.ends_with('/') || uri[root.size()] == '/');
        }

        struct folder {
            std::string uri;
            std::vector<std::string> projects;
            std::vector<std::string> dependencies;
        };

        std::vector<folder> read_folders(const json::array& entries) {
            std::vector<folder> result;
            for (const auto& entry : entries) {
                auto& item = result.emplace_back();
                item.uri = string_from(entry.at("uri"));
                auto paths = [&](const char* key, auto& output) {
                    if (const auto* list = entry.as_object().if_contains(key))
                        for (const auto& uri : list->as_array()) output.push_back(string_from(uri));
                };
                paths("projects", item.projects);
                paths("dependencies", item.dependencies);
            }
            return result;
        }

        class server {
        public:
            int run() {
                while (const auto bytes = read_packet()) {
                    boost::system::error_code error;
                    const auto packet = json::parse(*bytes, error);
                    if (error) {
                        fail(nullptr, -32700, "Parse error");
                        continue;
                    }
                    if (!packet.is_object()) {
                        fail(nullptr, -32600, "Invalid request");
                        continue;
                    }
                    const auto& message = packet.as_object();
                    const auto* method = message.if_contains("method");
                    const auto* id = message.if_contains("id");
                    if (!method || !method->is_string()) {
                        fail(id ? *id : json::value(nullptr), -32600, "Invalid request");
                        continue;
                    }
                    const std::string_view name = method->as_string();
                    if (name == "exit") return state == phase::shutdown ? 0 : 1;

                    try {
                        if (id) {
                            request(*id, name, message);
                        } else if (state == phase::running && message.contains("params")) {
                            notify(name, message.at("params"));
                        }
                    } catch (const std::exception& error) {
                        if (id) fail(*id, -32602, "Invalid parameters");
                        std::cerr << name << ": " << error.what() << '\n';
                    }
                }
                return state == phase::shutdown ? 0 : 1;
            }

        private:
            enum class phase { starting, running, shutdown };
            phase state = phase::starting;
            mamba::language_pack language;
            documents inputs;
            struct workspace {
                explicit workspace(const mamba::language_pack& language) : snapshot(language) {}

                analysis snapshot;
                std::set<std::string_view> overridden_modules;
            };
            using scope = std::pair<std::string, mamba::source_target>;
            std::map<scope, workspace> workspaces;
            std::vector<folder> folders;

            const folder* folder_for(std::string_view uri) const {
                const folder* best = nullptr;
                for (const auto& item : folders)
                    if ((!best || best->uri.size() < item.uri.size()) && contains_uri(item.uri, uri)) best = &item;
                return best;
            }

            void assign_projects() {
                std::set<std::string, std::less<>> entries;
                std::set<std::string, std::less<>> builds;
                for (auto& [uri, input] : inputs) {
                    if (uri.ends_with("/build.jvav")) {
                        builds.insert(parent_uri(uri));
                        input.project = uri;
                        continue;
                    }
                    input.project.clear();
                    const auto* owner = folder_for(uri);
                    if (owner) {
                        for (const auto& root : owner->projects) {
                            if (root.size() > input.project.size() && contains_uri(owner->uri, root) && contains_uri(root, uri))
                                input.project = root;
                        }
                    }
                    if (input.project.empty() && input.entry_point) entries.insert(parent_uri(uri));
                }

                for (auto& [uri, input] : inputs) {
                    if (!input.project.empty()) continue;
                    const auto* owner = folder_for(uri);
                    input.project = owner ? owner->uri : parent_uri(uri);
                    // A build description owns its entire src/ tree, even
                    // when the entry point lives in a deeper directory.
                    std::string_view detected;
                    std::string_view path = uri;
                    while (path.contains('/')) {
                        const auto child = path;
                        path = path.substr(0, path.rfind('/'));
                        if (owner && path.size() < owner->uri.size()) break;
                        if (builds.contains(path)) {
                            if (child.substr(path.size()) == "/src") detected = child;
                            else if (detected.empty()) detected = path;
                            break;
                        }
                        if (detected.empty() && entries.contains(path)) detected = path;
                    }
                    if (!detected.empty()) input.project = detected;
                }
            }

            // Keep the source available for open definition tabs even if a
            // workspace file later takes over the corresponding namespace.
            struct library_document {
                std::string name;
                source_text text;
            };

            const std::map<std::string, library_document> library = [] {
                std::map<std::string, library_document> sources;
                for (const auto& file : mamba::all_library_sources()) {
                    const auto uri = std::string("jvav-stdlib:/") + file.path;
                    sources.emplace(uri, library_document{ mamba::source_namespace(file.text), std::make_shared<const std::string>(file.text) });
                }
                return sources;
            }();
            // Architecture IDs are global, even in a file that has a namespace.
            // Keep the bundled ID-to-namespace mapping when a source is hidden.
            std::map<std::string, std::string_view, std::less<>> architecture_modules;

            scope scope_for(const std::string& uri) const {
                if (const auto it = inputs.find(uri); it != inputs.end())
                    return { it->second.project, mamba::editing_target(*it->second.text()) };
                return { "jvav-stdlib:", mamba::editing_target(*library.at(uri).text) };
            }

            void request(const json::value& id, std::string_view name, const json::object& message) {
                json::value result;
                if (state == phase::starting && name == "initialize") {
                    language = diagnostic_language(message);
                    if (const auto* params = message.if_contains("params"); params && params->is_object()) {
                        const auto& init = params->as_object();
                        if (const auto* roots = init.if_contains("workspaceFolders"); roots && roots->is_array())
                            folders = read_folders(roots->as_array());
                        if (const auto* root = init.if_contains("rootUri"); folders.empty() && root && root->is_string())
                            folders.push_back({ string_from(*root), {}, {} });
                    }
                    result = json::object{ { "capabilities", analysis::capabilities() } };
                    state = phase::running;
                } else if (state == phase::starting) {
                    return fail(id, -32002, "Server not initialized");
                } else if (state == phase::shutdown || name == "initialize") {
                    return fail(id, -32600, "Invalid request");
                } else if (name == "shutdown") {
                    state = phase::shutdown;
                } else if (name == "jvav/stdlibSource") {
                    const auto uri = string_from(message.at("params").at("uri"));
                    if (const auto file = library.find(uri); file != library.end()) result = *file->second.text;
                } else if (name == "textDocument/hover" || name == "textDocument/definition" ||
                           name == "textDocument/references" || name == "textDocument/completion" ||
                           name == "jvav/templateExpansion" || name == "jvav/analyzeFunction" || name == "jvav/compareFunction" ||
                           name == "textDocument/inlayHint" || name == "textDocument/codeLens" ||
                           name == "textDocument/codeAction" || name == "textDocument/prepareRename" ||
                           name == "textDocument/rename" || name == "textDocument/signatureHelp" ||
                           name == "textDocument/documentSymbol" || name == "textDocument/semanticTokens/full") {
                    const auto& params = message.at("params");
                    const auto uri = string_from(params.at("textDocument").at("uri"));
                    if (inputs.contains(uri) || library.contains(uri)) {
                        if (name == "jvav/analyzeFunction" || name == "jvav/compareFunction") {
                            const auto* version = params.at("textDocument").as_object().if_contains("version");
                            const auto file = inputs.find(uri);
                            if (version && file != inputs.end() && file->second.editor &&
                                file->second.editor->version != version->to_number<std::int64_t>())
                                return fail(id, -32801, "Document changed before analysis");
                        }
                        const auto key = scope_for(uri);
                        if (!workspaces.contains(key)) refresh(key);
                        result = workspaces.at(key).snapshot.request(name, params);
                    }
                    if (name == "textDocument/rename" && result.is_null())
                        return fail(id, -32803, "Cannot rename this symbol. Check for a reserved name, a conflict, a shared access or a read-only declaration.");
                } else {
                    return fail(id, -32601, "Method not found");
                }
                send({ { "id", id }, { "result", std::move(result) } });
            }

            void notify(std::string_view name, const json::value& params) {
                if (name == "jvav/workspaceFiles") {
                    update_saved_files(params);
                } else if (name == "textDocument/didOpen" || name == "textDocument/didChange" ||
                           name == "textDocument/didClose") {
                    update_editor(name, params);
                } else {
                    return;
                }

                assign_projects();
                std::set<scope> active;
                for (const auto& [uri, input] : inputs)
                    if (input.editor) active.insert(scope_for(uri));
                std::erase_if(workspaces, [&](const auto& entry) { return !active.contains(entry.first); });
                for (const auto& key : active) refresh(key);
            }

            void refresh(const scope& key) {
                try {
                    auto& state = workspaces.try_emplace(key, language).first->second;
                    auto sources = include_library(key, state.overridden_modules);
                    state.snapshot.update(sources);
                    if (update_architecture_overrides(state, sources)) {
                        sources = include_library(key, state.overridden_modules);
                        state.snapshot.update(sources);
                    }
                    std::size_t index = 0;
                    for (const auto& [uri, source] : sources) {
                        const auto current = index++;
                        const auto it = inputs.find(uri);
                        if (it == inputs.end() || !it->second.editor || scope_for(uri) != key) continue;
                        auto& editor = *it->second.editor;
                        auto diagnostics = state.snapshot.diagnostics(current);
                        if (editor.published && *editor.published == diagnostics) continue;
                        publish(uri, diagnostics, editor.version);
                        editor.published = std::move(diagnostics);
                    }
                } catch (...) {
                    workspaces.erase(key);
                    throw;
                }
            }

            bool update_architecture_overrides(workspace& state, const documents& sources) {
                std::set<std::string_view> workspace;
                std::size_t index = 0;
                for (const auto& [uri, input] : sources) {
                    const auto declarations = state.snapshot.architectures(index++);
                    if (declarations.empty()) continue;
                    const auto bundled = library.find(uri);
                    for (const auto& arch : declarations) {
                        if (bundled == library.end()) workspace.insert(arch.id.text);
                        else architecture_modules.emplace(arch.id.text, bundled->second.name);
                    }
                }
                std::set<std::string_view> next;
                for (const auto name : workspace) {
                    const auto found = architecture_modules.find(name);
                    if (found != architecture_modules.end()) next.insert(found->second);
                }
                if (next == state.overridden_modules) return false;
                state.overridden_modules = std::move(next);
                return true;
            }

            documents include_library(const scope& key, std::set<std::string_view> provided) const {
                const auto& [project, target] = key;
                const auto* owner = folder_for(project);
                documents sources;
                for (const auto& [uri, input] : inputs) {
                    if (uri != project && (uri.ends_with("/build.jvav") || project.ends_with("/build.jvav"))) continue;
                    if (input.project != project && (!owner || !std::ranges::any_of(owner->dependencies,
                        [&](const auto& root) { return contains_uri(root, uri); }))) continue;
                    if (!mamba::source_enabled(*input.text(), target)) continue;
                    sources[uri].saved = input.text();
                    if (!input.declared_namespace.empty()) provided.insert(input.declared_namespace);
                }
                for (const auto& [uri, file] : library) {
                    if (!provided.contains(file.name) && mamba::source_enabled(*file.text, target))
                        sources[uri].saved = file.text;
                }
                return sources;
            }

            void update_editor(std::string_view name, const json::value& params) {
                const auto& item = params.at("textDocument");
                const auto uri = string_from(item.at("uri"));
                if (library.contains(uri)) return;
                if (name == "textDocument/didClose") {
                    if (auto it = inputs.find(uri); it != inputs.end()) {
                        it->second.editor.reset();
                        if (!it->second.saved) inputs.erase(it);
                        else index_source(it->second);
                    }
                    publish(uri, {});
                    return;
                }

                const auto version = item.at("version").to_number<std::int64_t>();
                std::string text;
                if (name == "textDocument/didOpen") {
                    text = string_from(item.at("text"));
                } else {
                    const auto found = inputs.find(uri);
                    if (found == inputs.end() || !found->second.editor || version <= found->second.editor->version) return;
                    const auto& changes = params.at("contentChanges").as_array();
                    if (changes.empty() || changes.back().as_object().contains("range")) return;
                    text = string_from(changes.back().at("text"));
                }
                auto& input = inputs[uri];
                input.editor = buffer{ std::make_shared<const std::string>(std::move(text)), version, std::nullopt };
                index_source(input);
            }

            // VS Code reads workspace files through its filesystem provider.
            // A disk update must never overwrite an unsaved editor buffer.
            void update_saved_files(const json::value& params) {
                std::map<std::string, source_text> changes;
                for (const auto& file : params.at("files").as_array()) {
                    auto& text = changes[string_from(file.at("uri"))];
                    if (const auto* value = file.as_object().if_contains("text")) text = std::make_shared<const std::string>(string_from(*value));
                }
                const bool reset = params.at("reset").as_bool();
                if (reset) {
                    if (const auto* roots = params.as_object().if_contains("folders")) folders = read_folders(roots->as_array());
                    for (auto& [uri, input] : inputs) input.saved.reset();
                }
                for (auto& [uri, text] : changes) {
                    if (library.contains(uri)) continue;
                    auto& input = inputs[uri];
                    input.saved = std::move(text);
                    if (!input.editor && input.saved) index_source(input);
                }
                std::erase_if(inputs, [](const auto& entry) {
                    return !entry.second.editor && !entry.second.saved;
                });
            }
        };
    } // namespace
} // namespace jvav

int main() try {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    return jvav::server{}.run();
} catch (const std::exception& error) {
    std::cerr << "lsp: " << error.what() << '\n';
    return 1;
}
