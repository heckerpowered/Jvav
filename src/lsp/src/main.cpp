#include <analysis.h>
#include <conditions.h>
#include <code_analysis/lexer/lexer.h>
#include <code_analysis/standard_library.h>

#include <algorithm>
#include <atomic>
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
#elif defined(__APPLE__)
#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <csignal>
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
            struct revision {
                json::value params;
                std::atomic_bool analyzed{false};
            };
            struct batch {
                std::shared_ptr<revision> edit;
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

            void defer(const std::shared_ptr<revision>& edit) {
                replace(batch{ edit, {}, clock::now() + std::chrono::milliseconds(100) });
            }

            void enqueue(const json::object& request, bool immediate = false) {
                std::lock_guard lock(mutex);
                if (!pending) pending = batch{ {}, {}, clock::now() };
                if (immediate) pending->due = clock::now();
                pending->requests.push_back(request);
                wake.notify_one();
            }

            bool cancel(const json::value& id) {
                std::unique_lock lock(mutex);
                if (!pending) return false;
                const auto removed = std::erase_if(pending->requests, [&](const auto& request) { return request.at("id") == id; });
                lock.unlock();
                if (removed) fail(id, -32800, "Request cancelled");
                return removed != 0;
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
                std::jthread projects([this](std::stop_token stop) { analyze_projects(stop); });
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
            std::string machine;
            bool release = false, inactive_regions = false;
            mamba::definitions editor_flags;
            std::map<std::string, mamba::definitions> package_flags;
            std::map<std::string, condition_view> conditions;
            struct pending_edit {
                std::string uri;
                std::int64_t version;
                std::shared_ptr<analysis_queue::revision> edit;
                std::optional<analysis::name_completion> choices;
                bool preview = false;
                std::string preview_prefix{};

                std::string_view text() const { return edit->params.at("contentChanges").as_array().back().at("text").as_string(); }
            };
            struct project_preview {
                struct page {
                    std::string prefix;
                    analysis::name_completion choices;
                };
                std::string uri;
                std::string prefix;
                documents inputs;
                std::optional<analysis::name_completion> choices;
                std::optional<std::string> qualifier;
                bool clipped = false;
                std::optional<page> wider{};

                // Check the original inputs, including files filtered out by
                // the prefix. An edit can introduce a previously absent name.
                bool same_dependencies(const documents& sources) const {
                    return std::ranges::equal(sources, inputs, [&](const auto& a, const auto& b) {
                        return a.first == b.first && (a.first == uri || (a.second.text() == b.second.text() &&
                            a.second.index_only == b.second.index_only && a.second.signatures.target == b.second.signatures.target));
                    });
                }
            };
            struct project_work {
                std::unique_ptr<analysis> snapshot;
                std::optional<documents> next;
                json::array changes;
                std::set<analysis::header_language> searches;
                std::vector<json::object> requests;
                bool loading_headers = false;
                std::optional<project_preview> preview;
            };
            struct workspace {
                explicit workspace(const mamba::language_pack& language) : snapshot(std::make_unique<analysis>(language)) {}

                std::unique_ptr<analysis> snapshot;
                std::shared_ptr<project_work> pending;
                std::set<std::string_view> overridden_modules;
            };
            using scope = std::pair<std::string, mamba::source_target>;
            std::map<scope, workspace> workspaces;
            std::vector<folder> folders;

            // Only the input thread touches the current completion list. It
            // never needs the compiler lock to narrow a name or handle a delete.
            std::optional<pending_edit> typing;
            std::mutex compiler;
            std::condition_variable_any project_ready;
            analysis_queue queue;

            // Called with the compiler locked. Never wait for the compiler
            // while holding the queue lock: typing can replace the pending edit.
            void finish_pending(analysis_queue::clock::time_point until = analysis_queue::clock::time_point::max()) {
                auto batch = queue.take(until);
                if (!batch) return;
                if (batch->edit) {
                    try {
                        update_editor("textDocument/didChange", batch->edit->params);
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
                if (batch->edit) batch->edit->analyzed = true;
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

            bool defer_edit(const json::value& params) {
                const auto& document = params.at("textDocument");
                const auto uri = string_from(document.at("uri"));
                const auto version = document.at("version").to_number<std::int64_t>();
                const auto& edits = params.at("contentChanges").as_array();
                if (edits.empty() || edits.back().as_object().contains("range")) return false;
                // Incremental name completion cannot operate on a raw edit that
                // changes which parts of the source even exist.
                if (std::string_view(edits.back().at("text").as_string()).contains('#')) return false;
                if (typing && typing->uri != uri) return false;
                if (typing && version <= typing->version) return true;

                // Clients without stale-request support may consume diagnostics
                // for every revision, including two consecutive notifications.
                if (!typing || !cancels_stale_requests || typing->edit->analyzed) {
                    std::lock_guard access(compiler);
                    if (typing) finish_pending();
                    const auto input = inputs.find(uri);
                    if (input == inputs.end() || !input->second.editor || version <= input->second.editor->version || conditions.contains(uri)) return false;
                    const auto workspace = workspaces.find(scope_for(uri));
                    if (workspace == workspaces.end()) return false;
                    auto& project = workspace->second;
                    const auto& work = project.pending;
                    if (work && (!cancels_stale_requests || work->loading_headers || !work->requests.empty() ||
                                 !work->preview || work->preview->clipped || work->preview->uri != uri)) return false;
                    typing.emplace(pending_edit{uri, version, {}, {}});
                    if (work) {
                        // The first index is still being built. Consecutive
                        // characters can filter its current list just as
                        // they would after the full project has loaded.
                        typing->preview_prefix = work->preview->prefix;
                        typing->choices = std::exchange(work->preview->choices, {});
                        typing->preview = true;
                    }
                }
                typing->version = version;
                typing->edit = std::make_shared<analysis_queue::revision>();
                typing->edit->params = params;
                if (typing->choices && !typing->choices->update(typing->text())) typing->choices.reset();
                queue.defer(typing->edit);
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
                    if (input.project.empty() && input.index->entry_point) entries.insert(parent_uri(uri));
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

            // A definition tab can request any target's source. Only materialize
            // strings and completion metadata for the target currently in use.
            struct library_document {
                std::string_view original;
                source_text text{};
                std::shared_ptr<const source_index> index{};
                signature_index signatures{};
                source_text declarations{};
            };

            std::map<std::string, library_document> library = [] {
                std::map<std::string, library_document> sources;
                for (const auto& file : mamba::all_library_sources())
                    sources.emplace(std::string("jvav-stdlib:/") + file.path, library_document{file.text});
                return sources;
            }();

            static void load_library_source(const std::string& uri, library_document& file) {
                if (file.index) return;
                file.text = std::make_shared<const std::string>(file.original);
#ifdef JVAV_BUNDLED_INDEX
                struct library_entry {
                    std::string_view uri;
                    std::size_t first, count, constant, constants_count;
                    bool entry_point, declares_types, extensions, open_receiver;
                };
#include <library_index.inc>
                const auto match = std::ranges::lower_bound(catalog, uri, {}, &library_entry::uri);
                if (match == std::end(catalog) || match->uri != uri) throw std::logic_error("inconsistent standard library index");
                file.index = std::make_shared<const source_index>(mamba::source_scope(file.original), match->entry_point, match->declares_types, match->extensions, match->open_receiver);
                file.signatures = {std::span(signatures).subspan(match->first, match->count), 0, exclusions, std::span(constants).subspan(match->constant, match->constants_count), file.original};
#else
                file.index = index_source(file.original);
#endif
            }

            // Architecture IDs are global, even in a file that has a namespace.
            // Keep the bundled ID-to-namespace mapping when a source is hidden.
            std::map<std::string, std::string_view, std::less<>> architecture_modules;

            scope scope_for(const std::string& uri) const {
                if (const auto it = inputs.find(uri); it != inputs.end())
                    return { it->second.project, scope_target(uri, *it->second.text()) };
                return { "jvav-stdlib:", mamba::editing_target(library.at(uri).original) };
            }

            std::optional<json::value> complete_pending(const json::value& params) {
                if (typing->edit->analyzed) return {};
                if (!typing->preview_prefix.empty() && !analysis::preview_prefix(typing->text(), params).starts_with(typing->preview_prefix)) return {};
                auto matches = [&]() -> std::optional<json::value> {
                    if (!typing->choices) return {};
                    auto items = typing->choices->complete(params);
                    if (!items || !typing->preview) return items;
                    if (items->is_array()) {
                        if (items->as_array().empty()) return {};
                        return json::object{{"isIncomplete", true}, {"items", std::move(*items)}};
                    }
                    return items;
                };
                if (auto items = matches()) return items;

                // Only a completion request needs a rendered list. Capture the
                // previous revision under the lock, then bind the edit outside it.
                if (cancels_stale_requests) {
                    try {
                        std::unique_lock access(compiler);
                        if (typing->edit->analyzed) return {};
                        const auto key = scope_for(typing->uri);
                        const auto workspace = workspaces.find(key);
                        if (workspace != workspaces.end() && !workspace->second.pending) {
                            auto& project = workspace->second;
                            if (auto scope = project.snapshot->capture_scope(typing->uri, typing->text(), params)) {
                                scope->sources = include_library(key, project.overridden_modules);
                                access.unlock();
                                typing->choices = analysis::complete_edit(*scope, typing->uri, typing->text(), params, language);
                                typing->preview = true;
                                if (auto items = matches()) return items;
                            }
                        }
                    } catch (const std::exception& error) {
                        typing->choices.reset();
                        log_error("completion preview", error);
                    }
                }
                std::lock_guard access(compiler);
                if (typing->edit->analyzed) return {};
                const auto workspace = workspaces.find(scope_for(typing->uri));
                if (workspace == workspaces.end()) return {};
                const auto& work = workspace->second.pending;
                if (work && (!work->preview || work->loading_headers || work->preview->uri != typing->uri ||
                             work->preview->prefix != typing->preview_prefix)) return {};
                typing->choices = workspace->second.snapshot->edited_name(typing->uri, typing->text(), &params);
                typing->preview = bool(work);
                return matches();
            }

            void request(const json::value& id, std::string_view name, const json::object& message) {
                if (typing && state == phase::running && message.contains("params")) {
                    const auto& params = message.at("params");
                    const auto uri = params.try_at_pointer("/textDocument/uri");
                    if (uri && uri->is_string() && uri->as_string() == typing->uri) {
                        if (name == "textDocument/completion") {
                            if (auto items = complete_pending(params))
                                return send({ { "id", id }, { "result", std::move(*items) } });
                        } else if (cancels_stale_requests && (name == "textDocument/signatureHelp" || name == "textDocument/hover")) {
                            // Start the exact analysis now, but keep reading the
                            // next keystroke or completion request while it runs.
                            queue.enqueue(message, true);
                            return;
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
                        if (const auto target = params->try_at_pointer("/initializationOptions/target"); target && target->is_string())
                            machine = string_from(*target);
                        if (const auto profile = params->try_at_pointer("/initializationOptions/release")) release = *profile == true;
                        if (const auto regions = params->try_at_pointer("/initializationOptions/inactiveRegions")) inactive_regions = *regions == true;
                        if (const auto values = params->try_at_pointer("/initializationOptions/defines")) editor_flags = editor_definitions(*values);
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
                    if (const auto file = library.find(uri); file != library.end()) result = file->second.original;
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
                        if (name == "textDocument/completion" && conditions.contains(uri)) {
                            if (auto items = conditions.at(uri).complete(*inputs.at(uri).original(), params.at("position")))
                                return send({{"id", id}, {"result", std::move(*items)}});
                        }
                        const auto key = scope_for(uri);
                        if (!workspaces.contains(key)) refresh(key);
                        auto& project = workspaces.at(key);
                        std::optional<analysis::header_language> search;
                        if (project.pending) {
                            if (name == "textDocument/completion") {
                                try {
                                    result = preview_completion(project, key, uri, params, search);
                                } catch (const std::exception& error) {
                                    // A partial project can fail to bind a dependency.
                                    // Let the complete project answer this request.
                                    search.reset();
                                    project.pending->preview.reset();
                                    log_error("project preview", error);
                                }
                            }
                            if (!search && (result.is_null() || (result.is_array() && result.as_array().empty()))) {
                                project.pending->requests.push_back(message);
                                return;
                            }
                            if (cancels_stale_requests && result.is_array())
                                result = json::object{{"isIncomplete", true}, {"items", std::move(result)}};
                        } else result = project.snapshot->request(name, params, &search);
                        if (search) {
                            auto& work = start_analysis(project, include_library(key, project.overridden_modules), true);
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
                    if (queue.cancel(id)) return;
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
                if (name == "textDocument/didChange" && defer_edit(params)) return;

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
                            workspace.pending->preview.reset();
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
                    if (!active.contains(key)) cancel_analysis(project);
                std::erase_if(workspaces, [&](const auto& entry) { return !active.contains(entry.first); });
                for (const auto& key : active) refresh(key);
            }

            void cancel_requests(project_work& work) {
                for (const auto& message : work.requests)
                    fail(message.at("id"), -32801, "Document changed before analysis");
                work.requests.clear();
            }

            void cancel_analysis(workspace& project) {
                if (!project.pending) return;
                cancel_requests(*project.pending);
                project.pending.reset();
            }

            json::value preview_completion(workspace& project, const scope& key, const std::string& uri, const json::value& params, std::optional<analysis::header_language>& search) {
                auto& work = *project.pending;
                const auto current = inputs.find(uri);
                auto prefix = cancels_stale_requests && current != inputs.end() ? analysis::preview_prefix(*current->second.text(), params) : std::string{};
                auto& preview = work.preview;
                const auto qualifier = cancels_stale_requests && current != inputs.end() ? analysis::preview_qualifier(*current->second.text(), params) : std::nullopt;
                if (preview && (preview->uri != uri || preview->qualifier != qualifier)) preview.reset();
                const bool wider = preview && current != inputs.end() && prefix.size() < preview->prefix.size() && preview->prefix.starts_with(prefix);
                if (wider && preview->wider && preview->wider->prefix == prefix) {
                    auto& choices = preview->wider->choices;
                    if (choices.update(*current->second.text())) {
                        if (auto items = choices.complete(params)) return std::move(*items);
                    }
                }
                // Only narrow a complete set. A longer prefix can promote an
                // otherwise hidden auto-import into the first page.
                bool reuse = preview && (prefix == preview->prefix || (!preview->clipped && prefix.starts_with(preview->prefix)));
                if (reuse && current != inputs.end() && preview->inputs.at(uri).text() != current->second.text()) {
                    const auto& text = *current->second.text();
                    auto& choices = preview->choices;
                    if (!choices || !choices->update(text)) choices = project.snapshot->edited_name(uri, text, &params);
                    if (choices) {
                        if (auto items = choices->complete(params)) return std::move(*items);
                    }
                    reuse = false;
                }
                if (!reuse) {
                    auto sources = include_library(key, project.overridden_modules);
                    if (!sources.contains(uri)) return nullptr;
                    project_preview next{uri, prefix, sources, {}, qualifier};
                    if (qualifier) project.snapshot->select_member_sources(sources, uri, *qualifier);
                    else next.clipped = project.snapshot->select_preview_sources(sources, uri, prefix);
                    // Backspacing to a saturated list should not evict the
                    // more specific set the user is likely to type again.
                    // The extra page shares the preview's dependency lifetime.
                    if (wider && next.clipped && !work.loading_headers) {
                        auto page = project.snapshot->header_preview(language);
                        page->update(sources);
                        if (auto choices = page->edited_name(uri, *current->second.text(), &params)) {
                            if (auto items = choices->complete(params)) {
                                preview->wider.emplace(prefix, std::move(*choices));
                                return std::move(*items);
                            }
                        }
                    }
                    preview = std::move(next);
                    project.snapshot->update_preview(sources, language, qualifier ? uri : std::string_view{});
                }
                return project.snapshot->request("textDocument/completion", params, &search, work.loading_headers);
            }

            project_work& start_analysis(workspace& project, documents sources, bool loading_headers) {
                if (!project.pending) {
                    auto preview = project.snapshot->header_preview(language);
                    project.pending = std::make_shared<project_work>();
                    project.pending->snapshot = std::exchange(project.snapshot, std::move(preview));
                }
                auto& preview = project.pending->preview;
                if (preview && !preview->same_dependencies(sources)) preview.reset();
                project.pending->next = std::move(sources);
                project.pending->loading_headers = loading_headers;
                project_ready.notify_one();
                return *project.pending;
            }

            void refresh(const scope& key) {
                try {
                    const auto [it, created] = workspaces.try_emplace(key, language);
                    auto& project = it->second;
                    auto sources = include_library(key, project.overridden_modules);
                    const bool headers = enable_headers && key.second != mamba::source_target::vulkan;
                    const bool native = headers && analysis::needs_headers(sources);
                    const bool warming = cancels_stale_requests && (created || (project.pending && !project.pending->loading_headers));
                    if (project.pending && !native && !warming) {
                        cancel_analysis(project);
                        project.snapshot = std::make_unique<analysis>(language);
                    }
                    if (headers) {
                        const auto* owner = folder_for(key.first);
                        const auto nested = owner ? std::span<const std::string>(owner->projects) : std::span<const std::string>{};
                        project.snapshot->configure_headers(sources, header_flags, owner ? key.first : std::string_view{}, nested);
                    }
                    if (native || warming) {
                        if (project.pending) cancel_requests(*project.pending);
                        start_analysis(project, std::move(sources), native);
                        return;
                    }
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
                    if (auto view = conditions.find(uri); view != conditions.end())
                        view->second.diagnostics(diagnostics, *it->second.original());
                    if (editor.published && *editor.published == diagnostics) continue;
                    publish(uri, diagnostics, editor.version);
                    editor.published = std::move(diagnostics);
                }
            }

            // One worker owns the full project and its mutable Clang state
            // during initial indexing or a native import.
            // Keep just the newest revision of each project while it runs.
            void analyze_projects(std::stop_token stop) {
                std::unique_lock lock(compiler);
                auto ready = [](const auto& entry) { return entry.second.pending && entry.second.pending->next; };
                while (project_ready.wait(lock, stop, [&] { return std::ranges::any_of(workspaces, ready); })) {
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
                        if (enable_headers && key.second != mamba::source_target::vulkan)
                            work->snapshot->update_with_headers(sources, language, header_flags);
                        else work->snapshot->update(sources);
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
                        for (const auto& request : work->requests) fail(request.at("id"), -32603, "Project analysis failed");
                        log_error("project analysis", error);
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
                        else architecture_modules.emplace(arch.id.text, bundled->second.index->scope.name);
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

            documents include_library(const scope& key, std::set<std::string_view> provided) {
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
                    auto& source = sources[uri];
                    source.saved = input.text();
                    source.index = input.index;
                    source.project = project;
                    if (owner) {
                        for (const auto& root : owner->dependencies)
                            if (contains_uri(root, uri) && (source.project == project || root.size() > source.project.size())) source.project = root;
                    }
                    if (!input.index->scope.name.empty()) provided.insert(input.index->scope.name);
                }
                std::vector<std::string_view> texts;
                std::set<std::string_view> qualified;
                for (const auto& [path, source] : sources) {
                    texts.push_back(*source.text());
                    const auto& names = source.index->qualified_namespaces;
                    qualified.insert(names.begin(), names.end());
                }
                std::set<std::string_view> linked;
                for (const auto& selected : mamba::standard_library_for(texts, machine, target)) linked.insert(selected.path);
                // Project replacements can change inferred contracts even
                // in other modules. Use the live binder for that configuration.
                bool overridden = false;
                for (auto& [uri, file] : library) {
                    if (!mamba::source_enabled(file.original, target)) continue;
                    load_library_source(uri, file);
                    if (provided.contains(file.index->scope.name)) {
                        overridden = true;
                        continue;
                    }
                    auto& source = sources[uri];
                    source.saved = file.text;
                    source.index = file.index;
                    source.project = "$std";
                    source.index_only = !linked.contains(std::string_view(uri).substr(std::string_view("jvav-stdlib:/").size()));
#ifdef JVAV_BUNDLED_INDEX
                    if (project != "jvav-stdlib:" && !(source.index_only && qualified.contains(file.index->scope.name))) {
                        source.signatures = file.signatures;
                        source.signatures.target = 1u << static_cast<unsigned>(target);
                    }
#endif
                }
                for (auto& [uri, source] : sources) {
                    if (overridden) source.signatures = {};
                    if (source.signatures.constants.empty()) continue;
                    if (!source.index_only) {
                        source.signatures.constants = {};
                        continue;
                    }
                    auto& file = library.at(uri);
                    if (!file.declarations) {
                        // Preserve every offset and line for go-to-definition.
                        auto view = std::make_shared<std::string>(file.original);
                        for (const auto& constant : source.signatures.constants)
                            std::fill_n(view->begin() + constant.offset, constant.length, ' ');
                        file.declarations = std::move(view);
                    }
                    source.saved = file.declarations;
                }
                return sources;
            }

            mamba::source_target scope_target(const std::string& uri, std::string_view text) const {
                if (uri.ends_with("/build.jvav") || machine.empty() || machine == "jvm" || machine == "msil")
                    return mamba::editing_target(text);
                const auto target = machine == "vulkan" ? mamba::source_target::vulkan : mamba::source_target_for(machine);
                return mamba::source_enabled(text, target) ? target : mamba::editing_target(text);
            }

            void index_input(const std::string& uri, document& input) {
                const auto& raw = *input.original();
                input.selected.reset();
                const bool previous = conditions.erase(uri);
                if (raw.contains('#')) {
                    const bool script = uri.ends_with("/build.jvav");
                    auto flags = script ? mamba::target_conditions({}, false) : mamba::target_conditions(machine, release);
                    if (!script) {
                        flags.insert(editor_flags.begin(), editor_flags.end());
                        if (const auto it = package_flags.find(uri); it != package_flags.end())
                            flags.insert(it->second.begin(), it->second.end());
                    }
                    auto& view = conditions.try_emplace(uri, raw, std::move(flags), language).first->second;
                    if (view.selection.masked) input.selected = std::make_shared<const std::string>(std::move(*view.selection.masked));
                    else conditions.erase(uri);
                }
                input.index = index_source(*input.text());
                if (inactive_regions && input.editor && (previous || input.selected)) {
                    json::array ranges;
                    if (input.selected)
                        for (auto range : conditions.at(uri).selection.inactive) ranges.emplace_back(json::array{range.first, range.end});
                    send({{"method", "jvav/inactiveRegions"}, {"params", json::object{{"uri", uri}, {"version", input.editor->version}, {"ranges", std::move(ranges)}}}});
                }
            }

            void update_editor(std::string_view name, const json::value& params) {
                const auto& item = params.at("textDocument");
                const auto uri = string_from(item.at("uri"));
                if (uri.starts_with("jvav-stdlib:")) return;
                if (name == "textDocument/didClose") {
                    if (auto it = inputs.find(uri); it != inputs.end()) {
                        it->second.editor.reset();
                        if (!it->second.saved) {
                            inputs.erase(it);
                            conditions.erase(uri);
                        } else index_input(uri, it->second);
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
                index_input(uri, input);
            }

            // VS Code reads workspace files through its filesystem provider.
            // A disk update must never overwrite an unsaved editor buffer.
            void update_saved_files(const json::value& params) {
                std::map<std::string, source_text> changes;
                const bool reset = params.at("reset").as_bool();
                if (reset) package_flags.clear();
                for (const auto& file : params.at("files").as_array()) {
                    const auto uri = string_from(file.at("uri"));
                    auto& text = changes[uri];
                    if (const auto* flags = file.as_object().if_contains("defines")) package_flags[uri] = editor_definitions(*flags);
                    if (const auto* value = file.as_object().if_contains("text")) text = std::make_shared<const std::string>(string_from(*value));
                }
                if (reset) {
                    if (const auto* roots = params.as_object().if_contains("folders")) folders = read_folders(roots->as_array());
                    for (auto& [uri, input] : inputs) input.saved.reset();
                }
                for (auto& [uri, text] : changes) {
                    if (uri.starts_with("jvav-stdlib:")) continue;
                    auto& input = inputs[uri];
                    input.saved = std::move(text);
                    if (!input.editor && input.saved) index_input(uri, input);
                    if (!input.saved && !input.editor) conditions.erase(uri);
                }
                std::erase_if(inputs, [](const auto& entry) {
                    return !entry.second.editor && !entry.second.saved;
                });
                std::erase_if(conditions, [&](const auto& entry) { return !inputs.contains(entry.first); });
                if (reset) {
                    for (auto& [uri, input] : inputs)
                        if (input.editor && input.original()->contains('#')) index_input(uri, input);
                }
            }
        };
    } // namespace
} // namespace jvav

int main() try {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#elif defined(__APPLE__)
    // Boost.Process registers SIGCHLD for each Clang invocation. On macOS
    // the last handle can restore SIG_DFL while another thread is receiving
    // the signal. Keep one registration until all workers have joined.
    boost::asio::io_context signals;
    boost::asio::signal_set children(signals);
    children.add(SIGCHLD, boost::asio::signal_set_base::flags::restart);
#endif
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    return jvav::server{}.run();
} catch (const std::exception& error) {
    std::cerr << "lsp: " << error.what() << '\n';
    return 1;
}
