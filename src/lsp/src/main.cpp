#include <analysis.h>
#include <code_analysis/lexer/lexer.h>
#include <code_analysis/standard_library.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace jvav {
    namespace {
        // A Clang child can exit while this thread is blocked on stdin. A
        // SIGCHLD interruption must not look like EOF, even mid-packet.
        int read_byte() {
            for (;;) {
                const int c = std::getc(stdin);
                if (c != EOF || !std::ferror(stdin) || errno != EINTR) return c;
                std::clearerr(stdin);
            }
        }

        // Content-Length counts UTF-8 bytes. stdout is reserved for JSON-RPC.
        std::optional<std::string> read_packet() {
            std::optional<std::size_t> length;
            std::string header;
            for (;;) {
                header.clear();
                for (;;) {
                    const int c = read_byte();
                    if (c == EOF) return std::nullopt;
                    if (c == '\n') break;
                    header += static_cast<char>(c);
                }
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
            if (!length) throw std::runtime_error("Missing Content-Length");
            std::string bytes(*length, '\0');
            for (std::size_t read = 0; read < bytes.size();) {
                const auto count = std::fread(bytes.data() + read, 1, bytes.size() - read, stdin);
                read += count;
                if (std::ferror(stdin) && errno == EINTR) std::clearerr(stdin);
                else if (!count) throw std::runtime_error("Truncated message");
            }
            return bytes;
        }

        // Diagnostics and completion replies share stdout. Writing to stderr
        // also flushes stdout, so serialize both streams with the same lock.
        std::mutex output;

        void log_error(std::string_view operation, const std::exception& error) {
            std::lock_guard lock(output);
            std::cerr << operation << ": " << error.what() << '\n';
        }

        void send(json::object packet) {
            packet["jsonrpc"] = "2.0";
            const auto bytes = json::serialize(packet);
            std::lock_guard lock(output);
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
                    log_error("lsp", error);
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
            // Exact membership per project. Two projects may reference different
            // versions of the same namespace in one workspace.
            std::map<std::string, std::set<std::string>> project_files;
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
                if (const auto* projects = entry.as_object().if_contains("projectFiles")) {
                    for (const auto& [project, files] : projects->as_object()) {
                        auto& members = item.project_files[std::string(project)];
                        for (const auto& uri : files.as_array()) members.insert(string_from(uri));
                    }
                }
            }
            return result;
        }

        // Full-document sync lets us keep just the newest edit. A request
        // belongs to the version that was current when the client sent it.
        class analysis_queue {
        public:
            using clock = std::chrono::steady_clock;
            struct batch {
                json::value edit;
                std::vector<json::object> requests;
                clock::time_point due;
            };

            void replace(std::optional<batch> next) {
                std::unique_lock lock(mutex);
                auto previous = std::exchange(pending, std::move(next));
                lock.unlock();
                wake.notify_one();
                if (!previous) return;
                for (const auto& message : previous->requests)
                    fail(message.at("id"), -32801, "Document changed before analysis");
            }

            void defer(const json::value& edit) {
                replace(batch{ edit, {}, clock::now() + std::chrono::milliseconds(100) });
            }

            void enqueue(const json::object& request) {
                std::lock_guard lock(mutex);
                if (!pending) pending = batch{ {}, {}, clock::now() };
                pending->requests.push_back(request);
                wake.notify_one();
            }

            void cancel(const json::value& id) {
                std::unique_lock lock(mutex);
                if (!pending) return;
                const auto removed = std::erase_if(pending->requests, [&](const auto& request) { return request.at("id") == id; });
                lock.unlock();
                if (removed) fail(id, -32800, "Request cancelled");
            }

            std::optional<clock::time_point> wait(std::stop_token stop) {
                std::unique_lock lock(mutex);
                while (wake.wait(lock, stop, [&] { return pending.has_value(); })) {
                    const auto due = pending->due;
                    const bool replaced = wake.wait_until(lock, stop, due, [&] { return !pending || pending->due != due; });
                    if (stop.stop_requested()) return {};
                    if (!replaced) return due;
                }
                return {};
            }

            // Check the deadline again after acquiring the compiler. A new
            // keystroke may have postponed the batch while we waited for it.
            std::optional<batch> take(clock::time_point until) {
                std::lock_guard lock(mutex);
                if (!pending || pending->due > until) return {};
                return std::exchange(pending, std::nullopt);
            }

        private:
            std::optional<batch> pending;
            std::mutex mutex;
            std::condition_variable_any wake;
        };

        class server {
        public:
            int run() {
                std::jthread diagnostics([this](std::stop_token stop) { analyze_when_idle(stop); });
                std::jthread headers([this](std::stop_token stop) { analyze_headers(stop); });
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
                        log_error(name, error);
                    }
                }
                return state == phase::shutdown ? 0 : 1;
            }

        private:
            enum class phase { starting, running, shutdown };
            phase state = phase::starting;
            bool cancels_stale_requests = false;
            bool enable_headers = true;
            std::vector<std::string> header_flags;
            mamba::language_pack language;
            documents inputs;
            struct typing_session {
                std::string uri;
                std::int64_t version;
                analysis::name_completion choices;
            };
            struct header_work {
                std::unique_ptr<analysis> snapshot;
                std::optional<documents> next;
                json::array changes;
                std::set<analysis::header_language> searches;
                std::vector<json::object> requests;
                bool preview_ready = false;
                documents preview_sources;
                std::optional<typing_session> typing;
            };
            struct workspace {
                explicit workspace(const mamba::language_pack& language) : snapshot(std::make_unique<analysis>(language)) {}

                std::unique_ptr<analysis> snapshot;
                std::shared_ptr<header_work> pending;
                std::set<std::string_view> overridden_modules;
            };
            using scope = std::pair<std::string, mamba::source_target>;
            std::map<scope, workspace> workspaces;
            std::vector<folder> folders;

            // Only the input thread touches the current completion list. It
            // never needs the compiler lock to narrow a name or handle a delete.
            std::optional<typing_session> typing;
            std::mutex compiler;
            std::condition_variable_any header_ready;
            analysis_queue queue;

            // Called with the compiler locked. Never wait for the compiler
            // while holding the queue lock: typing can replace the pending edit.
            void finish_pending(analysis_queue::clock::time_point until = analysis_queue::clock::time_point::max()) {
                auto batch = queue.take(until);
                if (!batch) return;
                if (!batch->edit.is_null()) {
                    try {
                        update_editor("textDocument/didChange", batch->edit);
                        refresh_projects();
                    } catch (...) {
                        for (const auto& message : batch->requests) fail(message.at("id"), -32603, "Analysis failed");
                        throw;
                    }
                }
                for (const auto& message : batch->requests) {
                    const auto& id = message.at("id");
                    try {
                        respond(id, message.at("method").as_string(), message);
                    } catch (const std::exception&) {
                        fail(id, -32602, "Invalid parameters");
                    }
                }
            }

            void analyze_when_idle(std::stop_token stop) {
                while (auto due = queue.wait(stop)) {
                    try {
                        std::lock_guard access(compiler);
                        finish_pending(*due);
                    } catch (const std::exception& error) {
                        log_error("textDocument/didChange", error);
                    }
                }
            }

            bool defer_name_edit(const json::value& params) {
                const auto& document = params.at("textDocument");
                const auto uri = string_from(document.at("uri"));
                const auto version = document.at("version").to_number<std::int64_t>();
                const auto& edits = params.at("contentChanges").as_array();
                if (edits.empty() || edits.back().as_object().contains("range")) return false;
                const std::string_view text = edits.back().at("text").as_string();
                if (typing && typing->uri != uri) return false;
                if (typing && version <= typing->version) return true;

                if (!typing || !typing->choices.update(text)) {
                    std::lock_guard access(compiler);
                    const auto input = inputs.find(uri);
                    if (input == inputs.end() || !input->second.editor || version <= input->second.editor->version) return false;
                    const auto workspace = workspaces.find(scope_for(uri));
                    if (workspace == workspaces.end() || workspace->second.pending) return false;
                    auto choices = workspace->second.snapshot->edited_name(uri, text);
                    if (!choices) {
                        // Accepting a suggestion supersedes the partial word.
                        // Check the resulting call and import together, once.
                        if (typing) queue.replace(std::nullopt);
                        return false;
                    }
                    typing.emplace(uri, version, std::move(*choices));
                }
                typing->version = version;
                queue.defer(params);
                return true;
            }

            // These are editor refreshes, often sent between two characters.
            // Run them on the same version as diagnostics, off the input thread.
            bool background_request(std::string_view name, const json::value& params) const {
                if (!cancels_stale_requests) return false;
                if (name == "textDocument/codeAction") {
                    const auto trigger = params.try_at_pointer("/context/triggerKind");
                    return trigger && *trigger == 2;
                }
                return name == "textDocument/semanticTokens/full" || name == "textDocument/inlayHint" ||
                       name == "textDocument/codeLens" || name == "textDocument/documentSymbol";
            }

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
                if (typing && state == phase::running && message.contains("params")) {
                    const auto& params = message.at("params");
                    const auto uri = params.try_at_pointer("/textDocument/uri");
                    if (uri && uri->is_string() && uri->as_string() == typing->uri) {
                        if (name == "textDocument/completion") {
                            if (auto items = typing->choices.complete(params))
                                return send({ { "id", id }, { "result", std::move(*items) } });
                        } else if (background_request(name, params)) {
                            queue.enqueue(message);
                            return;
                        }
                    }
                }
                std::lock_guard access(compiler);
                finish_pending();
                respond(id, name, message);
            }

            void respond(const json::value& id, std::string_view name, const json::object& message) {
                json::value result;
                if (state == phase::starting && name == "initialize") {
                    language = diagnostic_language(message);
                    if (const auto* params = message.if_contains("params"); params && params->is_object()) {
                        const auto& init = params->as_object();
                        if (const auto enabled = params->try_at_pointer("/initializationOptions/cHeaders"))
                            enable_headers = *enabled == true;
                        if (const auto paths = params->try_at_pointer("/initializationOptions/cIncludePaths"); paths && paths->is_array())
                            for (const auto& path : paths->as_array())
                                if (path.is_string()) header_flags.push_back("-I" + string_from(path));
                        const auto cancel = params->try_at_pointer("/capabilities/general/staleRequestSupport/cancel");
                        cancels_stale_requests = cancel && *cancel == true;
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
                    else if (const auto source = analysis::builtin_source(uri)) result = *source;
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
                        auto& project = workspaces.at(key);
                        std::optional<analysis::header_language> search;
                        if (project.pending) {
                            if (name == "textDocument/completion") result = preview_completion(project, key, uri, params, search);
                            if (!search && (result.is_null() || (result.is_array() && result.as_array().empty()))) {
                                project.pending->requests.push_back(message);
                                return;
                            }
                            if (cancels_stale_requests && result.is_array())
                                result = json::object{{"isIncomplete", true}, {"items", std::move(result)}};
                        } else result = project.snapshot->request(name, params, &search);
                        if (search) {
                            auto& work = start_headers(project, include_library(key, project.overridden_modules));
                            work.searches.insert(*search);
                            work.requests.push_back(message);
                            return;
                        }
                    }
                    if (name == "textDocument/rename" && result.is_null())
                        return fail(id, -32803, "Cannot rename this symbol. Check for a reserved name, a conflict, a shared access or a read-only declaration.");
                } else {
                    return fail(id, -32601, "Method not found");
                }
                send({ { "id", id }, { "result", std::move(result) } });
            }

            void notify(std::string_view name, const json::value& params) {
                if (name == "$/cancelRequest") {
                    const auto& id = params.at("id");
                    queue.cancel(id);
                    std::lock_guard access(compiler);
                    for (auto& [key, project] : workspaces) {
                        if (!project.pending) continue;
                        if (std::erase_if(project.pending->requests, [&](const auto& request) { return request.at("id") == id; }))
                            return fail(id, -32800, "Request cancelled");
                    }
                    return;
                }
                if (name != "workspace/didChangeWatchedFiles" && name != "jvav/workspaceFiles" && name != "textDocument/didOpen" &&
                    name != "textDocument/didChange" && name != "textDocument/didClose") return;
                if (name == "textDocument/didChange" && defer_name_edit(params)) return;

                std::lock_guard access(compiler);
                if (typing && name == "textDocument/didClose" && params.at("textDocument").at("uri").as_string() == typing->uri)
                    queue.replace(std::nullopt);
                else
                    finish_pending();
                typing.reset();
                if (name == "workspace/didChangeWatchedFiles") {
                    const auto& changes = params.at("changes").as_array();
                    for (auto& [key, workspace] : workspaces) {
                        const bool dirty = workspace.snapshot->headers_changed(changes);
                        if (workspace.pending) {
                            workspace.pending->preview_sources.clear();
                            workspace.pending->typing.reset();
                            for (const auto& change : changes) workspace.pending->changes.push_back(change);
                        }
                        if (dirty || workspace.pending) refresh(key);
                    }
                    return;
                }
                if (name == "jvav/workspaceFiles") {
                    update_saved_files(params);
                } else {
                    update_editor(name, params);
                }

                refresh_projects();
            }

            void refresh_projects() {
                assign_projects();
                std::set<scope> active;
                for (const auto& [uri, input] : inputs)
                    if (input.editor) active.insert(scope_for(uri));
                for (auto& [key, project] : workspaces)
                    if (!active.contains(key)) cancel_headers(project);
                std::erase_if(workspaces, [&](const auto& entry) { return !active.contains(entry.first); });
                for (const auto& key : active) refresh(key);
            }

            void cancel_requests(header_work& work) {
                for (const auto& message : work.requests)
                    fail(message.at("id"), -32801, "Document changed before analysis");
                work.requests.clear();
            }

            void cancel_headers(workspace& project) {
                if (!project.pending) return;
                cancel_requests(*project.pending);
                project.pending.reset();
            }

            json::value preview_completion(workspace& project, const scope& key, const std::string& uri, const json::value& params, std::optional<analysis::header_language>& search) {
                auto& work = *project.pending;
                if (!work.preview_ready) {
                    auto sources = include_library(key, project.overridden_modules);
                    // While Clang runs, more edits can arrive at the same
                    // expression. Reuse the normal name filter only when all
                    // other files still refer to the same immutable buffers.
                    const bool same_scope = std::ranges::equal(sources, work.preview_sources, [&](const auto& a, const auto& b) {
                        return a.first == b.first && (a.first == uri || a.second.text() == b.second.text());
                    });
                    const auto input = sources.find(uri);
                    if (same_scope && input != sources.end()) {
                        const auto& text = *input->second.text();
                        if (!work.typing || work.typing->uri != uri || !work.typing->choices.update(text)) {
                            work.typing.reset();
                            if (auto choices = project.snapshot->edited_name(uri, text))
                                work.typing.emplace(uri, 0, std::move(*choices));
                        }
                        if (work.typing) {
                            if (auto items = work.typing->choices.complete(params)) return std::move(*items);
                        }
                    }
                    work.typing.reset();
                    work.preview_sources = sources;
                    project.snapshot->update_preview(sources, language);
                    work.preview_ready = true;
                }
                if (!project.snapshot->can_complete_while_loading(params)) return nullptr;
                return project.snapshot->request("textDocument/completion", params, &search);
            }

            header_work& start_headers(workspace& project, documents sources) {
                if (!project.pending) {
                    auto preview = project.snapshot->header_preview(language);
                    project.pending = std::make_shared<header_work>();
                    project.pending->snapshot = std::exchange(project.snapshot, std::move(preview));
                }
                project.pending->next = std::move(sources);
                project.pending->preview_ready = false;
                header_ready.notify_one();
                return *project.pending;
            }

            void refresh(const scope& key) {
                try {
                    auto& project = workspaces.try_emplace(key, language).first->second;
                    auto sources = include_library(key, project.overridden_modules);
                    const bool headers = enable_headers && key.second != mamba::source_target::vulkan;
                    if (headers) {
                        const auto* owner = folder_for(key.first);
                        const auto nested = owner ? std::span<const std::string>(owner->projects) : std::span<const std::string>{};
                        project.snapshot->configure_headers(sources, header_flags, owner ? key.first : std::string_view{}, nested);
                    }
                    if (headers && analysis::needs_headers(sources)) {
                        if (project.pending) cancel_requests(*project.pending);
                        start_headers(project, std::move(sources));
                        return;
                    }
                    cancel_headers(project);
                    if (headers) project.snapshot->update_with_headers(sources, language, header_flags);
                    else project.snapshot->update(sources);
                    finish_refresh(key, project, sources);
                } catch (...) {
                    workspaces.erase(key);
                    throw;
                }
            }

            void finish_refresh(const scope& key, workspace& project, const documents& sources) {
                if (update_architecture_overrides(project, sources)) return refresh(key);
                std::size_t index = 0;
                for (const auto& [uri, source] : sources) {
                    const auto current = index++;
                    const auto it = inputs.find(uri);
                    if (it == inputs.end() || !it->second.editor || scope_for(uri) != key) continue;
                    auto& editor = *it->second.editor;
                    auto diagnostics = project.snapshot->diagnostics(current);
                    if (editor.published && *editor.published == diagnostics) continue;
                    publish(uri, diagnostics, editor.version);
                    editor.published = std::move(diagnostics);
                }
            }

            // One worker owns all mutable Clang state for the active build.
            // Keep just the newest revision of each project while it runs.
            void analyze_headers(std::stop_token stop) {
                std::unique_lock lock(compiler);
                auto ready = [](const auto& entry) { return entry.second.pending && entry.second.pending->next; };
                while (header_ready.wait(lock, stop, [&] { return std::ranges::any_of(workspaces, ready); })) {
                    if (stop.stop_requested()) return;
                    const auto it = std::ranges::find_if(workspaces, ready);
                    const auto key = it->first;
                    const auto work = it->second.pending;
                    auto sources = std::move(*work->next);
                    work->next.reset();
                    auto changes = std::exchange(work->changes, {});
                    auto searches = std::exchange(work->searches, {});
                    lock.unlock();
                    try {
                        for (const auto mode : searches) work->snapshot->load_system_paths(mode, language);
                        if (!changes.empty()) work->snapshot->headers_changed(changes, false);
                        work->snapshot->update_with_headers(sources, language, header_flags);
                        lock.lock();
                        if (stop.stop_requested() || state != phase::running) return;
                        const auto current = workspaces.find(key);
                        // Closing the project, removing its imports or typing
                        // another edit revokes this job's right to publish.
                        if (current == workspaces.end() || current->second.pending != work || work->next) continue;
                        auto& project = current->second;
                        project.snapshot = std::move(work->snapshot);
                        project.pending.reset();
                        finish_refresh(key, project, sources);
                        for (const auto& request : work->requests) {
                            try {
                                respond(request.at("id"), request.at("method").as_string(), request);
                            } catch (const std::exception&) {
                                fail(request.at("id"), -32602, "Invalid parameters");
                            }
                        }
                    } catch (const std::exception& error) {
                        if (!lock.owns_lock()) lock.lock();
                        const auto current = workspaces.find(key);
                        if (current != workspaces.end() && (!current->second.pending || current->second.pending == work))
                            workspaces.erase(current);
                        for (const auto& request : work->requests) fail(request.at("id"), -32603, "Header analysis failed");
                        log_error("header analysis", error);
                    }
                }
            }

            bool update_architecture_overrides(workspace& state, const documents& sources) {
                std::set<std::string_view> workspace;
                std::size_t index = 0;
                for (const auto& [uri, input] : sources) {
                    const auto declarations = state.snapshot->architectures(index++);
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
                const std::set<std::string>* members = nullptr;
                if (owner) {
                    const auto it = owner->project_files.find(project);
                    if (it != owner->project_files.end()) members = &it->second;
                }
                documents sources;
                for (const auto& [uri, input] : inputs) {
                    if (uri != project && (uri.ends_with("/build.jvav") || project.ends_with("/build.jvav"))) continue;
                    if (members) {
                        if (!members->contains(uri)) continue;
                    } else if (input.project != project && (!owner || !std::ranges::any_of(owner->dependencies,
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
                if (uri.starts_with("jvav-stdlib:")) return;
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
                    if (uri.starts_with("jvav-stdlib:")) continue;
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
