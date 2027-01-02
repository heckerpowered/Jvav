#include <library_roles.h>
#include <analysis.h>
#include <conditions.h>
#include <microsoft.h>
#include <source_variants.h>
#include <messages.h>
#include <code_analysis/analysis_thread.h>
#include <code_analysis/lexer/lexer.h>
#include <code_analysis/standard_library.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#elif defined(__APPLE__)
#include <boost/asio/io_context.hpp>
#include <boost/asio/signal_set.hpp>
#include <csignal>
#include <pthread/qos.h>
#include <system_error>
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
            bool operator==(const folder&) const = default;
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

        bool token_request(std::string_view method) {
            return method == "textDocument/semanticTokens/full" || method == "textDocument/semanticTokens/full/delta" ||
                   method == "textDocument/semanticTokens/range";
        }

        struct superseded_edit {};

        // Full-document sync lets us keep just the newest edit. A request
        // belongs to the version that was current when the client sent it.
        class analysis_queue {
        public:
            using clock = std::chrono::steady_clock;
            // Revisions that overlap share the last stable snapshot. Only
            // the compiler lock holder writes it, once, before rebinding.
            struct hover_preview {
                analysis::edit_hovers entries;
                std::atomic_bool ready{false};
            };
            struct revision {
                json::value params;
                std::atomic_bool analyzed{false};
                std::shared_ptr<hover_preview> hovers;
                std::shared_ptr<const json::array> tokens; // Guarded by the queue mutex.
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

            void defer(const std::shared_ptr<revision>& edit, std::chrono::milliseconds grace) {
                replace(batch{ edit, {}, clock::now() + grace });
            }

            void resume(const std::shared_ptr<revision>& edit) {
                std::lock_guard lock(mutex);
                if (!pending || pending->edit != edit) return;
                pending->due = clock::now();
                wake.notify_one();
            }

            enum class timing { keep_deadline, expedite_batch };

            void enqueue(const json::object& request, timing when = timing::keep_deadline) {
                std::lock_guard lock(mutex);
                enqueue_locked(request, when);
            }

            std::shared_ptr<const json::array> request_tokens(const revision& edit, const json::object& request) {
                std::lock_guard lock(mutex);
                if (!edit.tokens) enqueue_locked(request, timing::expedite_batch);
                return edit.tokens;
            }

            // Requests may arrive before take(), during binding or after it.
            // Transfer the first two groups atomically with publishing the
            // snapshot for the third. A pending edit owns a newer revision.
            std::vector<json::object> tokens_ready(batch& active, std::shared_ptr<const json::array> tokens) {
                std::lock_guard lock(mutex);
                active.edit->tokens = std::move(tokens);
                std::vector<json::object> ready;
                auto collect = [&](batch& work) {
                    std::erase_if(work.requests, [&](const json::object& request) {
                        if (!token_request(request.at("method").as_string())) return false;
                        ready.push_back(request);
                        return true;
                    });
                };
                collect(active);
                if (pending && !pending->edit) {
                    collect(*pending);
                    if (pending->requests.empty()) pending.reset();
                }
                return ready;
            }

            bool has_newer_edit(const std::string& uri, std::int64_t version) {
                std::lock_guard lock(mutex);
                if (!pending || !pending->edit) return false;
                const auto& document = pending->edit->params.at("textDocument");
                return document.at("uri").as_string() == uri && document.at("version").to_number<std::int64_t>() > version;
            }

            bool supersedes(const documents& inputs, const documents& sources) {
                std::lock_guard lock(mutex);
                if (!pending || !pending->edit) return false;
                const auto& document = pending->edit->params.at("textDocument");
                const std::string_view uri = document.at("uri").as_string();
                const auto input = inputs.find(uri);
                return input != inputs.end() && input->second.editor && sources.contains(uri) &&
                       document.at("version").to_number<std::int64_t>() > input->second.editor->version;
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
            void enqueue_locked(const json::object& request, timing when) {
                if (!pending) pending = batch{ {}, {}, clock::now() };
                if (when == timing::expedite_batch) pending->due = clock::now();
                pending->requests.push_back(request);
                wake.notify_one();
            }

            std::optional<batch> pending;
            std::mutex mutex;
            std::condition_variable_any wake;
        };

        constexpr unsigned target_bit(mamba::source_target target) {
            return 1u << static_cast<unsigned>(target);
        }

        constexpr bool supports_headers(unsigned targets) {
            return (targets & ~(target_bit(mamba::source_target::vulkan) | target_bit(mamba::source_target::wasm))) != 0;
        }

        struct summarized_call {
            std::string_view space, path;
            bool variadic;
        };

#ifdef JVAV_BUNDLED_INDEX
        namespace bundled {
            struct library_entry {
                std::string_view uri;
                std::size_t first, count, constant, constants_count;
                bool entry_point, declares_types, extensions, open_receiver;
                unsigned static_imports;
                std::size_t name, names_count;
                std::string_view space;
                std::size_t path, imports, qualified, rooted;
                bool default_hash;
                std::size_t effect, effect_count;
                std::size_t member, member_count;
            };
#include <library_index.inc>
        }
#endif

        class server {
        public:
            int run() {
                mamba::analysis_thread diagnostics([this](std::stop_token stop) { analyze_when_idle(stop); });
                mamba::analysis_thread projects([this](std::stop_token stop) { analyze_projects(stop); });
#ifdef __APPLE__
                // Keep the input loop responsive during parallel compilation.
                pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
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
            std::set<std::int64_t> diagnostic_tags;
            bool resolves_documentation = false;
            bool resolves_details = false;
            bool enable_headers = true;
            std::vector<std::string> header_flags;
            mamba::language_pack language;
            documents inputs;
            std::string machine;
            bool release = false, inactive_regions = false, test_discovery = false;
            mamba::definitions editor_flags;
            std::map<std::string, mamba::definitions> package_flags;
            std::map<std::string, condition_view> conditions;
            // Keep one input-only view for consecutive edits in the same
            // buffer. Share source text and indexes, never worker symbols.
            struct completion_catalog {
                documents sources;
                std::unique_ptr<analysis> preview;

                bool accepts(const std::string& uri, const source_index& index) const {
                    const auto& previous = *sources.at(uri).index;
                    return index.entry_point == previous.entry_point && index.targets == previous.targets &&
                           index.scope.name == previous.scope.name && index.scope.imports == previous.scope.imports;
                }
            };

            struct pending_edit {
                std::string uri;
                std::int64_t version;
                std::shared_ptr<analysis_queue::revision> edit;
                std::optional<analysis::name_completion> choices;
                std::optional<analysis::name_completion> erased{};
                bool coalesce_replacement = false;
                bool preview = false;
                std::string preview_prefix{};
                analysis::signature_preview signature{};
                analysis::member_preview members{};
                std::optional<completion_catalog> catalog{};

                std::optional<condition_view::body> body{condition_view::body{0, 0}};
                std::string prefix{}, masked_prefix{}, masked_text{};

                std::string_view raw_text() const { return edit->params.at("contentChanges").as_array().back().at("text").as_string(); }
                std::string_view text() const { return masked_text.empty() ? raw_text() : std::string_view(masked_text); }

                // Keep raw bytes for the next incremental change. Only the
                // completion preview consumes the selected branch.
                void update_preview(bool deleting) {
                    const auto raw = raw_text();
                    if (!choices) choices = std::exchange(erased, {});
                    if (!body || !raw.starts_with(prefix) || !body->accepts(raw, prefix.size())) {
                        body.reset();
                        choices.reset();
                        catalog.reset();
                        return;
                    }
                    if (body->offset) {
                        masked_text = masked_prefix;
                        masked_text.append(raw.substr(body->offset));
                    }
                    if (choices && !choices->update(text())) {
                        // Backspace can temporarily erase the whole word. Only
                        // restore the page if the next edit passes update's
                        // prefix and surrounding text checks again.
                        if (deleting && preview && preview_prefix.empty() && choices->reusable())
                            erased = std::exchange(choices, {});
                        else choices.reset();
                    }
                }

                bool can_preview(const json::value& params) const {
                    const auto line = params.try_at_pointer("/position/line");
                    return body && (!body->line || (line && line->to_number<std::size_t>() >= body->line));
                }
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
                        const auto& [source_uri, current] = a;
                        const auto& [saved_uri, saved] = b;
                        if (source_uri != saved_uri) return false;
                        if (source_uri == uri) return true;

                        return current.text() == saved.text() &&
                               current.index_only == saved.index_only && current.link_imports == saved.link_imports &&
                               current.signatures.target == saved.signatures.target;
                    });
                }
            };
            // Only initial indexing and header imports can hold requests
            // outside the edit queue. Count jobs until their worker lets go.
            std::atomic_size_t project_jobs{0};
            struct project_work {
                explicit project_work(std::atomic_size_t& jobs) : jobs(jobs) { ++jobs; }
                ~project_work() { --jobs; }

                std::atomic_size_t& jobs;
                std::unique_ptr<analysis> snapshot;
                std::optional<documents> next;
                bool awaiting_edit = false;
                json::array changes;
                std::set<analysis::header_language> searches;
                std::vector<json::object> requests;
                bool loading_headers = false;
                std::optional<documents> c_preview;
                struct suggestion {
                    std::string uri;
                    json::value position;
                    analysis::name_completion choices;
                };
                std::optional<suggestion> first_letter;
                std::optional<std::pair<std::string, analysis::signature_preview>> call;
                std::optional<project_preview> preview;
                std::map<std::string, json::array, std::less<>> bound_tokens;
            };
            // Keys own their namespace. Spellings refer to the immutable library
            // catalog, never an editor buffer or a previous binding.
            struct deferred_module {
                std::unordered_set<std::string_view> names;
                std::unordered_set<std::string_view> members, methods, accessors;
                std::unordered_set<std::string_view> static_receivers;
                std::vector<std::string_view> implementations;
                std::span<const summarized_call> calls;
            };
            using deferred_imports = std::map<std::string, deferred_module, std::less<>>;
            struct workspace {
                explicit workspace(const mamba::language_pack& language) : snapshot(std::make_unique<analysis>(language)) {}

                std::unique_ptr<analysis> snapshot;
                std::shared_ptr<project_work> pending;
                std::set<std::string_view> overridden_modules;
                deferred_imports deferred;
                bool full_workspace = false;
                bool full_library = false;
                std::optional<analysis::unbound_members> member_providers;
                // URI keys reference the immutable library map. The catalog
                // retains all providers for completion and import lookup.
                std::set<std::string_view> catalog_only;
                bool imports_only() const { return !catalog_only.empty(); }

                // Canonical inputs before Clang adds generated headers. The
                // worker and completion previews take independent snapshots.
                documents sources;

                documents binding_sources() const {
                    documents result;
                    for (const auto& [uri, source] : sources)
                        if (!catalog_only.contains(uri)) result.emplace_hint(result.end(), uri, source);
                    return result;
                }

                const documents& startup_sources() const {
                    return pending && pending->c_preview ? *pending->c_preview : sources;
                }
            };
            using scope = std::pair<std::string, unsigned>;
            std::map<scope, workspace> workspaces;
            struct token_snapshot {
                std::string id;
                json::array data;
            };
            std::mutex token_mutex;
            std::map<std::string, token_snapshot> token_history;
            std::size_t token_revision = 0;
            std::vector<folder> folders;

            // Only the input thread touches the current completion list. It
            // never needs the compiler lock to narrow a name or handle a delete.
            std::optional<pending_edit> typing;
            std::mutex compiler;
            std::condition_variable_any project_ready;
            analysis_queue queue;

            // Called with the compiler locked. Never wait for the compiler
            // while holding the queue lock: typing can replace the pending edit.
            void prepare_hovers(const std::shared_ptr<analysis_queue::hover_preview>& preview, const std::string& uri) {
                if (!preview || preview->ready) return;
                try {
                    const auto workspace = workspaces.find(scope_for(uri));
                    if (workspace != workspaces.end() && !workspace->second.pending)
                        preview->entries = workspace->second.snapshot->capture_hovers(uri);
                } catch (const std::exception& error) {
                    log_error("hover preview", error);
                }
                preview->ready = true;
            }

            void finish_pending(analysis_queue::clock::time_point until = analysis_queue::clock::time_point::max()) {
                auto batch = queue.take(until);
                if (!batch) return;
                if (batch->edit) {
                    try {
                        // A cancelled keystroke needs no documentation. Keep
                        // proof and markup generation off the completion path.
                        if (batch->edit->hovers && !batch->edit->hovers->ready)
                            prepare_hovers(batch->edit->hovers, string_from(batch->edit->params.at("textDocument").at("uri")));
                        update_editor("textDocument/didChange", batch->edit->params, [&](const std::string& uri, json::array data) {
                            if (uri != batch->edit->params.at("textDocument").at("uri").as_string()) return;
                            auto tokens = std::make_shared<const json::array>(std::move(data));
                            for (const auto& message : queue.tokens_ready(*batch, tokens))
                                send({{"id", message.at("id")}, {"result", publish_tokens(uri, message.at("params"), *tokens)}});
                        });
                    } catch (const superseded_edit&) {
                        for (const auto& message : batch->requests) fail(message.at("id"), -32801, "Document changed during analysis");
                        batch->edit->analyzed = true;
                        return;
                    } catch (...) {
                        for (const auto& message : batch->requests) fail(message.at("id"), -32603, "Analysis failed");
                        throw;
                    }
                }
                if (batch->edit && !batch->requests.empty() && cancels_stale_requests) {
                    const auto& document = batch->edit->params.at("textDocument");
                    if (queue.has_newer_edit(string_from(document.at("uri")), document.at("version").to_number<std::int64_t>())) {
                        for (const auto& message : batch->requests) fail(message.at("id"), -32801, "Document changed during analysis");
                        batch->edit->analyzed = true;
                        return;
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

            static bool replaces_text(std::string_view before, std::string_view after) {
                const auto prefix = std::ranges::mismatch(before, after).in1 - before.begin();
                before.remove_prefix(prefix);
                after.remove_prefix(prefix);
                return !before.ends_with(after) && !after.ends_with(before);
            }

            bool defer_edit(const json::value& params, const json::array& changes) {
                const auto& document = params.at("textDocument");
                const auto uri = string_from(document.at("uri"));
                const auto version = document.at("version").to_number<std::int64_t>();
                const auto& edits = params.at("contentChanges").as_array();
                if (edits.empty() || edits.back().as_object().contains("range")) return false;
                if (typing && typing->uri != uri) return false;
                if (typing && version <= typing->version) return true;

                // Clients without stale-request support may consume diagnostics
                // for every revision, including two consecutive notifications.
                const bool can_replace = typing && cancels_stale_requests;
                std::unique_lock access(compiler, std::defer_lock);
                // Even after diagnostics finish, a refresh may still own the
                // compiler. Do not stall the input thread behind that request.
                const bool overlapping = can_replace && (!typing->edit->analyzed || !access.try_lock());
                // On the first character VS Code schedules quick suggestions
                // after didChange. Let that request use the warmed scope before
                // the first incomplete statement takes the compiler lock.
                const auto inserted = cancels_stale_requests && changes.size() == 1 ? identifier_length(changes.front()) : 0;
                const bool first_letter = inserted == 1 && !typing;
                if (!overlapping) {
                    // A completed edit can still have queued refresh requests.
                    // Don't synchronously compute them for an obsolete version.
                    if (typing && cancels_stale_requests) queue.replace(std::nullopt);
                    if (!access) access.lock();
                    if (typing) finish_pending();
                    const auto input = inputs.find(uri);
                    if (input == inputs.end() || !input->second.editor || version <= input->second.editor->version) return false;
                    const auto workspace = workspaces.find(scope_for(uri));
                    if (workspace == workspaces.end()) return false;
                    auto& project = workspace->second;
                    const auto& work = project.pending;
                    if (work && (!cancels_stale_requests || work->loading_headers || !work->requests.empty() ||
                                 !work->preview || work->preview->clipped || work->preview->uri != uri)) return false;
                    // Keep only owned previews. update_preview verifies both
                    // sides of the edited identifier and its original prefix.
                    analysis::signature_preview signature;
                    analysis::member_preview members;
                    std::optional<analysis::name_completion> choices;
                    std::optional<completion_catalog> catalog;
                    if (typing && !work) {
                        signature = std::move(typing->signature);
                        members = std::move(typing->members);
                        catalog = std::move(typing->catalog);
                        if (cancels_stale_requests && typing->preview && typing->preview_prefix.empty()) {
                            if (typing->choices && typing->choices->reusable()) choices = std::move(typing->choices);
                            else if (!typing->choices) choices = std::move(typing->erased);
                        }
                    }
                    typing.emplace(pending_edit{uri, version, {}, std::move(choices)});
                    // A replacement can select a different specialization.
                    // Coalesce rapid rewrites until a request needs the text.
                    typing->coalesce_replacement = cancels_stale_requests &&
                        replaces_text(*input->second.original(), edits.back().at("text").as_string());
                    typing->preview = typing->choices.has_value();
                    typing->signature = std::move(signature);
                    typing->members = std::move(members);
                    if (cancels_stale_requests && !work) {
                        if (project.sources.contains(uri) && !uri.starts_with("jvav-stdlib:")) {
                            if (!catalog || !catalog->accepts(uri, *input->second.index))
                                catalog.emplace(project.sources, project.snapshot->header_preview(language));
                            typing->catalog = std::move(catalog);
                        }
                    }
                    if (const auto view = conditions.find(uri); view != conditions.end()) {
                        typing->body = view->second.plain_body();
                        if (typing->body) {
                            typing->prefix = input->second.original()->substr(0, typing->body->offset);
                            typing->masked_prefix = input->second.text()->substr(0, typing->body->offset);
                        }
                    }
                    if (work) {
                        // The first index is still being built. Consecutive
                        // characters can filter its current list just as
                        // they would after the full project has loaded.
                        typing->preview_prefix = work->preview->prefix;
                        typing->choices = std::exchange(work->preview->choices, {});
                        typing->preview = true;
                    }
                    access.unlock();
                }
                typing->version = version;
                auto revision = std::make_shared<analysis_queue::revision>();
                if (cancels_stale_requests)
                    revision->hovers = overlapping ? typing->edit->hovers : std::make_shared<analysis_queue::hover_preview>();
                typing->edit = std::move(revision);
                typing->edit->params = params;
                typing->update_preview(changes.size() == 1 && changes.front().at("text").as_string().empty());
                if (cancels_stale_requests && changes.size() == 1) {
                    try {
                        prepare_previews(changes.front(), typing->coalesce_replacement ? 0 : inserted);
                    } catch (const std::exception& error) {
                        log_error("edit preview", error);
                    }
                }
                // A prefetched request normally follows the edit in the same
                // read. Give it a short head start over background binding.
                const bool captured = inserted && typing->choices && typing->preview_prefix.empty();
                // Replacements don't trigger quick suggestions. Only batch
                // them when the worker is still processing the previous edit.
                const bool rewriting = typing->coalesce_replacement;
                const bool coalesce = rewriting ? overlapping : first_letter;
                const auto grace = captured ? 1 : coalesce ? 22 : rewriting || overlapping ? 0 : inserted ? 6 : 2;
                queue.defer(typing->edit, std::chrono::milliseconds(grace));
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
                return name.starts_with("textDocument/semanticTokens/") || name == "textDocument/inlayHint" ||
                       name == "textDocument/codeLens" || name == "textDocument/documentSymbol" ||
                       name == "textDocument/foldingRange" || name == "textDocument/documentHighlight";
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

            // A definition tab can request any platform's source. Keep the
            // selector mask with the text so project edits need not rescan it.
            struct library_document {
                const mamba::library_source& source;
                std::string_view path{source.path};
                std::string_view original{source.text};
                unsigned targets{library_targets(source)};
                source_text text{};
                std::shared_ptr<const source_index> index{};
                signature_index signatures{};
                library_page completions{};
                source_text declarations{};

                // Keep a single copy of an inactive generated header. Only
                // an import, override or explicit open needs its full text.
                const source_text& full_text() {
                    if (!text) text = std::make_shared<const std::string>(original);
                    return text;
                }

                const source_text& declaration_text() {
                    if (!declarations) {
                        // Preserve every offset and line for go-to-definition.
                        auto view = std::make_shared<std::string>(original);
                        for (const auto& constant : signatures.constants)
                            std::fill_n(view->begin() + constant.offset, constant.length, ' ');
                        declarations = std::move(view);
                    }
                    return declarations;
                }
            };

            std::map<std::string, library_document> library = [] {
                std::map<std::string, library_document> sources;
                for (const auto& file : mamba::all_library_sources())
                    sources.emplace(std::string("jvav-stdlib:/") + file.path, library_document{file});
                return sources;
            }();

            static void index_library_source(const std::string& uri, library_document& file) {
                if (file.index) return;
#ifdef JVAV_BUNDLED_INDEX
                using namespace bundled;
                const auto match = std::ranges::lower_bound(catalog, uri, {}, &library_entry::uri);
                if (match == std::end(catalog) || match->uri != uri) {
                    // A missing precomputed row must not leave a checkout
                    // document without an index for the next workspace refresh.
                    file.index = index_source(file.original, file.targets);
                    return;
                }
                auto index = std::make_shared<source_index>();
                index->scope.name = match->space;
                for (auto name : std::span(paths).subspan(match->path, match->imports)) index->scope.imports.emplace_back(name);
                for (auto name : std::span(paths).subspan(match->path + match->imports, match->qualified)) index->qualified_namespaces.emplace(name);
                for (auto name : std::span(paths).subspan(match->path + match->imports + match->qualified, match->rooted)) index->rooted_modules.emplace(name);
                index->entry_point = match->entry_point;
                index->declares_types = match->declares_types;
                index->extensions = match->extensions;
                index->open_receiver = match->open_receiver;
                index->targets = file.targets;
                index->default_hash = match->default_hash;
                file.index = std::move(index);
                file.signatures = {std::span(signatures).subspan(match->first, match->count), 0, exclusions, std::span(constants).subspan(match->constant, match->constants_count), file.original, (match->static_imports & file.targets) == file.targets, 0, std::span(effects + match->effect, match->effect_count)};
                file.completions = {std::span(names).subspan(match->name, match->names_count), {labels, sizeof(labels) - 1}, {items, sizeof(items) - 1}, 0, match->name, std::span(receivers).subspan(match->member, match->member_count)};
#else
                file.index = index_source(file.original, file.targets);
#endif
            }

            // Architecture IDs are global, even in a file that has a namespace.
            // Keep the bundled ID-to-namespace mapping when a source is hidden.
            std::map<std::string, std::string_view, std::less<>> architecture_modules;

            scope scope_for(const std::string& uri) const {
                if (const auto it = inputs.find(uri); it != inputs.end())
                    return { it->second.project, scope_targets(uri, it->second.index->targets) };
                return { "jvav-stdlib:", scope_targets(uri, library.at(uri).targets) };
            }

            completion_catalog* current_catalog(bool names_only = false) {
                if (!typing->catalog) return nullptr;
                const auto text = typing->text();
                auto& catalog = *typing->catalog;
                auto index = index_source(text);
                // A module or target change needs the worker to select sources
                // again. Never offer imports from the previous project.
                if (!catalog.accepts(typing->uri, *index)) return nullptr;
                auto& current = catalog.sources.at(typing->uri);
                current.saved = std::make_shared<const std::string>(text);
                current.index = std::move(index);
                current.completions = {};
                const auto plan = catalog.preview->plan_headers(catalog.sources, language);
                if (plan == analysis::header_plan::load) {
                    if (!names_only) return nullptr;
                    auto sources = catalog.preview->cpp_completion_sources(catalog.sources, language);
                    if (!sources) return nullptr;
                    catalog.sources = std::move(*sources);
                }
                if (plan == analysis::header_plan::cached_c) catalog.preview->attach_c_headers(catalog.sources);
                return &catalog;
            }

            // An empty preview array leaves the request pending. An object
            // already carries its own isIncomplete flag, even with no items.
            static std::optional<json::value> preview_response(std::optional<json::value> items) {
                if (!items || !items->is_array()) return items;
                if (items->as_array().empty()) return std::nullopt;
                return json::object{{"isIncomplete", true}, {"items", std::move(*items)}};
            }

            std::optional<json::value> complete_from_catalog(const json::value& params) {
                const auto qualifier = analysis::preview_qualifier(typing->text(), params);
                auto* catalog = current_catalog(!qualifier);
                if (!catalog) return {};
                if (qualifier)
                    return catalog->preview->startup_members(catalog->sources, typing->uri, params, *qualifier, language);
                return preview_response(catalog->preview->complete_startup(catalog->sources, typing->uri, params, language));
            }

            std::optional<json::value> complete_local_member(const json::value& params) {
                if (!cancels_stale_requests || !typing->body) return {};
                const auto query = analysis::member_preview::parse(typing->text(), params);
                if (!query) return {};
                if (auto items = typing->members.lookup(*query)) return items;
                // Rendering a receiver can instantiate generic extensions.
                // Pay that cost only for an actual member request.
                std::unique_lock access(compiler, std::try_to_lock);
                if (!access) return {};
                const auto workspace = workspaces.find(scope_for(typing->uri));
                if (workspace == workspaces.end() || workspace->second.pending) return {};
                const auto& project = workspace->second;
                if (project.imports_only() && !project.member_providers) return {};
                const auto* missing = project.imports_only() ? &*project.member_providers : nullptr;
                return typing->members.capture(*project.snapshot, typing->uri, *query, missing);
            }

            std::optional<json::value> complete_pending(const json::value& params) {
                if (auto items = complete_local_member(params)) return items;
                if (typing->edit->analyzed) return {};
                if (!typing->preview_prefix.empty() && !analysis::preview_prefix(typing->text(), params).starts_with(typing->preview_prefix)) return {};
                auto matches = [&]() -> std::optional<json::value> {
                    if (!typing->choices) return {};
                    auto items = typing->choices->complete(params);
                    if (!items || !typing->preview) return items;
                    if (typing->preview_prefix.empty() && typing->choices->complete_members()) return items;
                    return preview_response(std::move(items));
                };
                if (auto items = matches()) return items;

                // Only a completion request needs a rendered list. Capture the
                // previous revision under the lock, then bind the edit outside it.
                if (cancels_stale_requests) {
                    try {
                        std::unique_lock access(compiler, std::try_to_lock);
                        if (typing->edit->analyzed) return {};
                        if (!access) return complete_from_catalog(params);
                        const auto key = scope_for(typing->uri);
                        const auto workspace = workspaces.find(key);
                        if (workspace != workspaces.end() && !workspace->second.pending) {
                            auto& project = workspace->second;
                            if (project.imports_only()) {
                                access.unlock();
                                return complete_from_catalog(params);
                            }
                            const auto qualifier = analysis::preview_qualifier(typing->text(), params);
                            // Filtering a factory or property result can repeat
                            // template checks for every overload. Use the same
                            // validated page as the initial dot.
                            const bool chained = qualifier && qualifier->contains('.');
                            if (chained) {
                                if (auto items = complete_from_catalog(params)) return items;
                            }
                            if (auto member = project.snapshot->edited_member(typing->uri, typing->text(), params)) {
                                typing->choices = std::move(member);
                                typing->preview = true;
                                return matches();
                            }
                            // A single identifier edit can use the exact scope
                            // already bound at this position. The preview checks
                            // both sides of the word and parses the new syntax.
                            if (!qualifier) {
                                if (auto name = project.snapshot->edited_name(typing->uri, typing->text(), &params)) {
                                    typing->choices = std::move(name);
                                    typing->preview = true;
                                    if (auto items = matches()) return items;
                                }
                            } else if (const auto trigger = params.try_at_pointer("/context/triggerCharacter"); !chained && trigger && *trigger == ".") {
                                // A receiver typed in the same burst may not
                                // exist in the previous semantic snapshot yet.
                                if (auto items = complete_from_catalog(params)) return items;
                            }
                            if (auto scope = project.snapshot->capture_scope(typing->uri, typing->text(), params)) {
                                access.unlock();
                                typing->choices = analysis::complete_edit(*scope, typing->uri, typing->text(), params, language);
                                typing->preview = true;
                                if (auto items = matches()) return items;
                                // A changed receiver needs the pending revision.
                                // Do not look it up against the old binding again.
                                if (qualifier) return {};
                            }
                        }
                    } catch (const std::exception& error) {
                        typing->choices.reset();
                        log_error("completion preview", error);
                    }
                }
                std::unique_lock access(compiler, std::defer_lock);
                if (!cancels_stale_requests) access.lock();
                else if (!access.try_lock()) return {};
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

            // An editor can batch several keystrokes in one change. Only
            // advance the UTF-16 cursor by byte count for ASCII identifiers.
            static std::size_t identifier_length(const json::value& change) {
                const auto inserted = std::string_view(change.at("text").as_string());
                if (inserted.empty() || !std::string_view("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_").contains(inserted.front())) return 0;
                return inserted.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") == inserted.npos ? inserted.size() : 0;
            }

            static json::value after_insertion(const json::value& range, std::size_t length) {
                auto cursor = range.at("start");
                cursor.at("character") = cursor.at("character").to_number<std::size_t>() + length;
                return json::object{{"position", std::move(cursor)}};
            }

            void prepare_previews(const json::value& change, std::size_t inserted) {
                const auto* range = change.as_object().if_contains("range");
                if (!range || !typing->body || range->at("start").at("line").to_number<std::size_t>() < typing->body->line) return;
                std::unique_lock access(compiler, std::try_to_lock);
                if (!access) return;
                const auto workspace = workspaces.find(scope_for(typing->uri));
                if (workspace == workspaces.end() || workspace->second.pending) return;
                typing->signature.prepare(*workspace->second.snapshot, typing->uri, typing->text(), change);
                // Capture an owned identifier list before diagnostics take
                // the compiler lock. The editor may ask several frames later.
                if (workspace->second.imports_only() || !inserted || typing->choices || range->at("start") != range->at("end")) return;
                const auto params = after_insertion(*range, inserted);
                if (analysis::preview_qualifier(typing->text(), params)) return;
                auto choices = workspace->second.snapshot->edited_name(typing->uri, typing->text(), &params);
                if (!choices || !choices->reusable()) return;
                typing->choices = std::move(choices);
                typing->preview = true;
            }

            json::value hover_pending(const json::value& params) {
                const auto& preview = typing->edit->hovers;
                if (!preview || typing->edit->analyzed) return nullptr;
                if (!preview->ready) {
                    std::unique_lock access(compiler, std::try_to_lock);
                    if (!access || typing->edit->analyzed) return nullptr;
                    prepare_hovers(preview, typing->uri);
                }
                return preview->entries.lookup(typing->text(), params, language);
            }

            json::value preview_signature(const analysis& snapshot, const documents& sources, const std::string& uri, std::size_t cursor, analysis::signature_preview& preview, bool loading_headers = false) const {
                try {
                    return snapshot.startup_signature(sources, uri, cursor, preview, language, loading_headers);
                } catch (const std::exception& error) {
                    // An incomplete provider can depend on another file.
                    // Fall back to the same request against the full project.
                    log_error("signature preview", error);
                    return nullptr;
                }
            }

            json::value signature_pending(const json::value& params) {
                if (typing->edit->analyzed) return nullptr;
                const auto text = typing->text();
                const auto cursor = analysis::text_before_cursor(text, params).size();
                auto cached = typing->signature.lookup(text, cursor);
                if (!cached.is_null()) return cached;
                std::unique_lock access(compiler, std::try_to_lock);
                if (typing->edit->analyzed) return nullptr;
                if (access) {
                    const auto workspace = workspaces.find(scope_for(typing->uri));
                    if (workspace != workspaces.end() && !workspace->second.pending) {
                        auto hint = workspace->second.snapshot->edited_signature(typing->uri, text, cursor, typing->signature);
                        if (!hint.is_null()) return hint;
                    }
                    access.unlock();
                }
                if (auto* catalog = current_catalog())
                    return preview_signature(*catalog->preview, catalog->sources, typing->uri, cursor, typing->signature);
                return nullptr;
            }

            // The immutable catalog outlives every completion list. Resolve
            // only display fields: the import edit belongs to the requesting
            // document, not to the library that supplied the symbol.
            void expand_library_item(json::value& item) const {
#ifdef JVAV_BUNDLED_INDEX
                const auto row = item.try_at_pointer("/data/library");
                if (!row || !row->is_number()) return;
                const auto index = row->to_number<std::size_t>();
                if (index >= std::size(bundled::names)) return;
                const auto& entry = bundled::names[index];
                const auto label = std::string_view(bundled::labels + entry.label, entry.length);
                if (entry.instruction || item.at("label").as_string() != label) return;
                const bool localized = entry.localized != entry.end && std::string_view(language(mamba::msg::diagnostic_language)) == "zh";
                const auto start = localized ? entry.localized : entry.item;
                const auto end = localized ? entry.end : entry.localized;
                auto original = json::parse(std::string_view(bundled::items + start, end - start));
                item.as_object().erase("data");
                for (auto field : {"detail", "documentation", "data"})
                    if (auto* value = original.as_object().if_contains(field)) item.as_object()[field] = std::move(*value);
#else
                (void)item;
#endif
            }

            // Live previews may disappear before resolve. Retain immutable
            // display fields, never the compilation or an editor buffer.
            struct completion_details {
                std::string label;
                json::value detail, documentation;
            };
            std::mutex completion_mutex;
            std::deque<completion_details> recent_details;
            std::uint64_t next_detail = 0;

            void defer_details(json::array& items) {
                constexpr std::size_t capacity = 2048;
                std::lock_guard lock(completion_mutex);
                std::size_t count = 0;
                for (auto& item : items) {
                    auto& fields = item.as_object();
                    if (fields.contains("data")) continue;
                    // VS Code displays detail right in the list unless a
                    // label description (e.g. the import path) replaces it.
                    const bool has_description = fields.contains("jvavImport") || item.try_at_pointer("/labelDetails/description");
                    auto* detail = has_description ? fields.if_contains("detail") : nullptr;
                    auto* docs = fields.if_contains("documentation");
                    if (!docs && (!detail || !detail->is_string() || detail->as_string().size() < 32)) continue;
                    // Keep oversized user comments out of the session cache.
                    const auto* body = docs && docs->is_object() ? docs->as_object().if_contains("value") : docs;
                    if ((body && (!body->is_string() || body->as_string().size() > 4096)) ||
                        (detail && (!detail->is_string() || detail->as_string().size() > 2048))) continue;
                    if (count++ == capacity) break;
                    if (recent_details.size() == capacity) recent_details.pop_front();
                    recent_details.push_back({string_from(fields.at("label")), detail ? std::move(*detail) : json::value{}, docs ? std::move(*docs) : json::value{}});
                    fields.erase("documentation");
                    if (detail) fields.erase("detail");
                    fields["data"] = json::object{{"display", next_detail++}};
                }
            }

            void resolve_details(json::value& item) {
                expand_library_item(item);
                if (const auto key = item.try_at_pointer("/data/display"); key && key->is_number()) {
                    const auto id = key->to_number<std::uint64_t>();
                    std::lock_guard lock(completion_mutex);
                    const auto first = next_detail - recent_details.size();
                    if (id < first || id >= next_detail) return;
                    const auto& fields = recent_details[id - first];
                    if (item.at("label").as_string() != fields.label) return;
                    if (!fields.detail.is_null()) item.as_object()["detail"] = fields.detail;
                    if (!fields.documentation.is_null()) item.as_object()["documentation"] = fields.documentation;
                    item.as_object().erase("data");
                }
                microsoft::resolve_completion(item);
            }

            // Overloads can share a row only if accepting either item would
            // do the same thing. Keep distinct imports, snippets and commands.
            static bool same_completion(const json::object& a, const json::object& b) {
                auto matches = [](const json::object& left, const json::object& right) {
                    for (const auto& field : left) {
                        const auto key = field.key();
                        if (key == "detail" || key == "documentation" || key == "jvavImportEdit") continue;
                        const auto* other = right.if_contains(key);
                        if (!other || *other != field.value()) return false;
                    }
                    return true;
                };
                return matches(a, b) && matches(b, a);
            }

            // The catalog normally leaves signatures for completionItem/resolve.
            // Only repeated function labels can need them to group a cold page.
            void expand_library_overloads(json::array& items) const {
#ifdef JVAV_BUNDLED_INDEX
                std::unordered_map<std::string_view, std::size_t> first;
                std::vector<std::size_t> repeated;
                for (std::size_t i = 0; i < items.size(); ++i) {
                    const auto& item = items[i].as_object();
                    const auto* data = item.if_contains("data");
                    if (!data || !data->is_object() || !data->as_object().contains("library") || item.at("kind") != 3) continue;
                    auto [entry, added] = first.emplace(item.at("label").as_string(), i);
                    if (added) continue;
                    if (entry->second != items.size()) repeated.push_back(std::exchange(entry->second, items.size()));
                    repeated.push_back(i);
                }
                for (const auto i : repeated) expand_library_item(items[i]);
#else
                (void)items;
#endif
            }

            void group_overloads(json::array& items) const {
                if (items.size() < 2) return;
                expand_library_overloads(items);
                std::unordered_multimap<std::string_view, std::size_t> names;
                std::map<std::size_t, std::vector<std::size_t>> groups;
                for (std::size_t i = 0; i < items.size(); ++i) {
                    const auto& item = items[i].as_object();
                    const auto* kind = item.if_contains("kind");
                    if (!kind || (*kind != 2 && *kind != 3) || item.contains("data")) continue;
                    const auto* detail = item.if_contains("detail");
                    if (!detail || !detail->is_string() || !std::string_view(detail->as_string()).contains("fun ")) continue;
                    const std::string_view label = item.at("label").as_string();
                    const auto [first, last] = names.equal_range(label);
                    const auto found = std::find_if(first, last, [&](const auto& entry) { return same_completion(items[entry.second].as_object(), item); });
                    if (found == last) names.emplace(label, i);
                    else groups[found->second].push_back(i);
                }
                if (groups.empty()) return;
                const bool chinese = std::string_view(language(mamba::msg::diagnostic_language)) == "zh";
                std::vector<std::size_t> positions(items.size());
                for (const auto& [first, rest] : groups) {
                    auto& item = items[first].as_object();
                    std::string docs;
                    auto append_docs = [&](const json::value& entry) {
                        const auto* text = entry.as_object().if_contains("documentation");
                        if (text && text->is_object()) text = text->as_object().if_contains("value");
                        if (!text || !text->is_string()) return;
                        if (!docs.empty()) docs += "\n\n";
                        docs += std::string_view(text->as_string());
                    };
                    append_docs(items[first]);
                    std::set<std::string_view> signatures{std::string_view(item.at("detail").as_string())};
                    for (auto i : rest) {
                        positions[i] = first + 1;
                        const std::string_view signature = items[i].at("detail").as_string();
                        if (!signatures.insert(signature).second) continue;
                        if (!docs.empty()) docs += "\n\n---\n\n";
                        docs += "```jvav\n";
                        docs += signature;
                        docs += "\n```";
                        append_docs(items[i]);
                    }
                    if (signatures.size() == 1) continue;
                    auto& label = item["labelDetails"];
                    if (label.is_null()) label.emplace_object();
                    auto& badge = label.as_object()["detail"];
                    if (badge.is_null()) badge.emplace_string();
                    badge.as_string() += "  (+" + std::to_string(signatures.size() - 1) + (chinese ? " 重载)" : signatures.size() == 2 ? " overload)" : " overloads)");
                    item["documentation"] = json::object{{"kind", "markdown"}, {"value", std::move(docs)}};
                }
                // Older clients encode a shared import as the position of an
                // earlier item. Translate those positions during compaction.
                std::size_t out = 0;
                for (std::size_t i = 0; i < items.size(); ++i) {
                    if (positions[i]) {
                        positions[i] = positions[positions[i] - 1];
                        continue;
                    }
                    auto* origin = items[i].as_object().if_contains("jvavImport");
                    if (origin && origin->is_number()) *origin = positions.at(origin->to_number<std::size_t>());
                    positions[i] = out;
                    if (i != out) items[out] = std::move(items[i]);
                    ++out;
                }
                items.erase(items.begin() + out, items.end());
            }

            void send_completions(const json::value& id, json::value result) {
                auto* items = result.is_object() ? result.as_object().if_contains("items") : &result;
                if (items && items->is_array()) {
                    group_overloads(items->as_array());
                    if (resolves_details) defer_details(items->as_array());
                    else for (auto& item : items->as_array()) {
                        expand_library_item(item);
                        if (!resolves_documentation) microsoft::resolve_completion(item);
                    }
                }
                send({{"id", id}, {"result", std::move(result)}});
            }

            void request(const json::value& id, std::string_view name, const json::object& message) {
                if (state == phase::running && name == "completionItem/resolve" && message.contains("params")) {
                    auto item = message.at("params");
                    resolve_details(item);
                    return send({{"id", id}, {"result", std::move(item)}});
                }
                if (typing && state == phase::running && message.contains("params")) {
                    const auto& params = message.at("params");
                    const auto uri = params.try_at_pointer("/textDocument/uri");
                    if (uri && uri->is_string() && uri->as_string() == typing->uri) {
                        if (name == "textDocument/completion" && typing->can_preview(params)) {
                            // VS Code can send completion before signatureHelp
                            // for the same keystroke. Keep reading requests
                            // while the ordinary list waits for diagnostics.
                            const auto trigger = params.try_at_pointer("/context/triggerCharacter");
                            if (cancels_stale_requests && trigger && (*trigger == "(" || *trigger == "," || *trigger == ":")) {
                                queue.enqueue(message);
                                return;
                            }
                            if (auto items = complete_pending(params)) {
                                send_completions(id, std::move(*items));
                                queue.resume(typing->edit);
                                return;
                            }
                            if (cancels_stale_requests) {
                                queue.enqueue(message, analysis_queue::timing::expedite_batch);
                                return;
                            }
                        } else if (cancels_stale_requests && (name == "textDocument/signatureHelp" || name == "textDocument/hover") && typing->can_preview(params)) {
                            if (name == "textDocument/signatureHelp") {
                                auto result = signature_pending(params);
                                if (!result.is_null()) return send({ { "id", id }, { "result", std::move(result) } });
                            } else {
                                auto result = hover_pending(params);
                                if (!result.is_null()) return send({ { "id", id }, { "result", std::move(result) } });
                            }
                            // Start the exact analysis now, but keep reading the
                            // next keystroke or completion request while it runs.
                            queue.enqueue(message, analysis_queue::timing::expedite_batch);
                            return;
                        } else if (cancels_stale_requests && token_request(name) && !typing->edit->analyzed) {
                            if (auto tokens = queue.request_tokens(*typing->edit, message))
                                send({{"id", id}, {"result", publish_tokens(typing->uri, params, *tokens)}});
                            return;
                        } else if (background_request(name, params)) {
                            queue.enqueue(message);
                            return;
                        }
                    }
                }
                std::lock_guard access(compiler);
                finish_pending();
                if (state == phase::running && machine.empty() && message.contains("params")) {
                    const auto& params = message.at("params");
                    const auto uri = params.try_at_pointer("/textDocument/uri");
                    const auto line = params.try_at_pointer("/position/line");
                    if (uri && uri->is_string() && line) {
                        const auto path = string_from(*uri);
                        const auto view = conditions.find(path);
                        if (view != conditions.end() && view->second.select_line(line->to_number<std::size_t>())) {
                            auto& input = inputs.at(path);
                            const auto previous = input.index;
                            select_source(input, view->second);
                            refresh_edit(path, *previous);
                        }
                    }
                }
                respond(id, name, message);
            }

            // The viewport can arrive before the first full request. Its
            // relative offsets start at the document origin and it must not
            // replace the full document's delta history.
            static json::object viewport_tokens(const json::value& range, const json::array& data) {
                auto position = [](const json::value& point) {
                    return std::pair{point.at("line").to_number<std::size_t>(), point.at("character").to_number<std::size_t>()};
                };
                const auto start = position(range.at("start"));
                const auto end = position(range.at("end"));
                json::array result;
                std::size_t line = 0, column = 0, i = 0;
                auto rest = data.end();
                for (; i < data.size(); i += 5) {
                    const auto delta = data[i].to_number<std::size_t>();
                    line += delta;
                    column = (delta ? 0 : column) + data[i + 1].to_number<std::size_t>();
                    if (std::pair{line, column} >= end) break;
                    if (!result.empty() || std::pair{line, column + data[i + 2].to_number<std::size_t>()} <= start) continue;
                    result = {line, column};
                    rest = data.begin() + i + 2;
                }
                if (!result.empty()) result.insert(result.end(), rest, data.begin() + i);
                return {{"data", std::move(result)}};
            }

            json::object publish_tokens(const std::string& uri, const json::value& params, const json::array& data) {
                if (const auto* range = params.as_object().if_contains("range")) return viewport_tokens(*range, data);
                std::lock_guard lock(token_mutex);
                auto& previous = token_history[uri];
                const auto* requested = params.as_object().if_contains("previousResultId");
                const auto id = std::to_string(++token_revision);
                json::object result{{"resultId", id}};
                if (!requested || previous.id.empty() || !requested->is_string() || requested->as_string() != previous.id) {
                    result["data"] = data;
                } else {
                    const auto& old = previous.data;
                    const auto common = std::min(old.size(), data.size());
                    std::size_t prefix = 0, suffix = 0;
                    while (prefix < common && old[prefix] == data[prefix]) ++prefix;
                    prefix -= prefix % 5;
                    while (suffix < common - prefix && old[old.size() - suffix - 1] == data[data.size() - suffix - 1]) ++suffix;
                    suffix -= suffix % 5;
                    json::array edits;
                    if (prefix + suffix != data.size() || data.size() != old.size()) {
                        json::array replacement(data.begin() + prefix, data.end() - suffix);
                        edits.push_back(json::object{{"start", prefix}, {"deleteCount", old.size() - prefix - suffix}, {"data", std::move(replacement)}});
                    }
                    result["edits"] = std::move(edits);
                }
                previous = {id, data};
                return result;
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
                        if (const auto tests = params->try_at_pointer("/initializationOptions/testDiscovery")) test_discovery = *tests == true;
                        if (const auto regions = params->try_at_pointer("/initializationOptions/inactiveRegions")) inactive_regions = *regions == true;
                        if (const auto values = params->try_at_pointer("/initializationOptions/defines")) editor_flags = editor_definitions(*values);
                        if (const auto enabled = params->try_at_pointer("/initializationOptions/cHeaders"))
                            enable_headers = *enabled == true;
                        if (const auto paths = params->try_at_pointer("/initializationOptions/cIncludePaths"); paths && paths->is_array())
                            for (const auto& path : paths->as_array())
                                if (path.is_string()) header_flags.push_back("-I" + string_from(path));
                        const auto cancel = params->try_at_pointer("/capabilities/general/staleRequestSupport/cancel");
                        cancels_stale_requests = cancel && *cancel == true;
                        const auto tags = params->try_at_pointer("/capabilities/textDocument/publishDiagnostics/tagSupport/valueSet");
                        if (tags && tags->is_array())
                            for (const auto& tag : tags->as_array())
                                if (tag.is_int64()) diagnostic_tags.insert(tag.as_int64());
                        const auto properties = params->try_at_pointer("/capabilities/textDocument/completion/completionItem/resolveSupport/properties");
                        resolves_documentation = properties && properties->is_array() && std::ranges::any_of(properties->as_array(), [](const auto& key) { return key == "documentation"; });
                        resolves_details = resolves_documentation && std::ranges::any_of(properties->as_array(), [](const auto& key) { return key == "detail"; });
                        if (const auto* roots = init.if_contains("workspaceFolders"); roots && roots->is_array())
                            folders = read_folders(roots->as_array());
                        if (const auto* root = init.if_contains("rootUri"); folders.empty() && root && root->is_string())
                            folders.push_back({ string_from(*root), {}, {} });
                    }
                    result = json::object{ { "capabilities", analysis::capabilities() } };
                    if (resolves_documentation)
                        result.at("capabilities").at("completionProvider").as_object()["resolveProvider"] = true;
                    state = phase::running;
                } else if (state == phase::starting) {
                    return fail(id, -32002, "Server not initialized");
                } else if (state == phase::shutdown || name == "initialize") {
                    return fail(id, -32600, "Invalid request");
                } else if (name == "shutdown") {
                    state = phase::shutdown;
                } else if (name == "workspace/symbol") {
                    for (auto& [key, project] : workspaces) {
                        if (!project.pending) continue;
                        project.pending->requests.push_back(message);
                        return;
                    }
                    json::array items;
                    for (const auto& [key, project] : workspaces) {
                        if (!project.snapshot) continue;
                        auto matches = project.snapshot->workspace_symbols(message.at("params").at("query").as_string());
                        for (auto& match : matches) items.push_back(std::move(match));
                    }
                    result = std::move(items);
                } else if (name == "jvav/stdlibSource") {
                    const auto uri = string_from(message.at("params").at("uri"));
                    if (const auto file = library.find(uri); file != library.end()) result = file->second.source.original_text();
                    else if (const auto source = analysis::builtin_source(uri)) result = *source;
                } else if (name == "textDocument/hover" || name == "textDocument/definition" ||
                           name == "textDocument/references" || name == "textDocument/completion" ||
                           name == "jvav/templateExpansion" || name == "jvav/analyzeFunction" || name == "jvav/compareFunction" || name == "jvav/previewFix" ||
                           name == "textDocument/inlayHint" || name == "textDocument/codeLens" ||
                           name == "textDocument/codeAction" || name == "textDocument/prepareRename" ||
                           name == "textDocument/rename" || name == "textDocument/signatureHelp" ||
                           name == "textDocument/formatting" || name == "textDocument/rangeFormatting" || name == "textDocument/onTypeFormatting" ||
                           name == "textDocument/foldingRange" || name == "textDocument/selectionRange" || name == "textDocument/documentHighlight" ||
                           name == "textDocument/typeDefinition" || name == "textDocument/implementation" || name == "textDocument/prepareCallHierarchy" ||
                           name == "textDocument/prepareTypeHierarchy" || name == "typeHierarchy/supertypes" || name == "typeHierarchy/subtypes" ||
                           name == "callHierarchy/incomingCalls" || name == "callHierarchy/outgoingCalls" ||
                           name == "textDocument/documentSymbol" || token_request(name)) {
                    const auto& params = message.at("params");
                    const bool hierarchy = name.starts_with("callHierarchy/") || name.starts_with("typeHierarchy/");
                    const auto uri = string_from(params.at(hierarchy ? "item" : "textDocument").at("uri"));
                    if (inputs.contains(uri) || library.contains(uri)) {
                        if (name == "jvav/analyzeFunction" || name == "jvav/compareFunction" || name == "jvav/previewFix") {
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
                        if (!workspaces.contains(key)) {
                            release_inactive_workspaces();
                            refresh(key);
                        }
                        auto& project = workspaces.at(key);
                        // Incoming uses can live in any unopened module. A pending
                        // request comes back here once the current snapshot is ready.
                        if (!project.pending && !project.full_workspace) {
                            if (name == "textDocument/references") {
                                if (auto hits = project.snapshot->workspace_references(project.sources, uri, params))
                                    return send({{"id", id}, {"result", std::move(*hits)}});
                            }
                            if (needs_workspace_bodies(project, uri, name, params)) {
                                project.full_workspace = true;
                                refresh(key);
                            }
                        }
                        std::optional<analysis::header_language> search;
                        if (!project.pending && project.imports_only()) {
                            bool expand = library.contains(uri) || !project.sources.contains(uri) || name == "jvav/previewFix";
                            if (!expand && name == "textDocument/completion") {
                                if (auto page = catalog_names(project, uri, params)) return send_completions(id, std::move(*page));
                                expand = true;
                            }
                            if (!expand && name == "textDocument/signatureHelp" && project.snapshot->needs_library_signature(params, project.sources)) {
                                analysis::signature_preview preview;
                                const auto& text = *project.sources.at(uri).text();
                                const auto cursor = analysis::text_before_cursor(text, params).size();
                                auto answer = preview_signature(*project.snapshot, project.sources, uri, cursor, preview);
                                if (!answer.is_null()) return send({{"id", id}, {"result", std::move(answer)}});
                                expand = true;
                            }
                            if (!expand && name == "textDocument/codeAction") {
                                if (auto actions = project.snapshot->catalog_actions(params, project.sources, language, project.member_providers && project.member_providers->generic_providers_bound))
                                    return send({{"id", id}, {"result", std::move(*actions)}});
                                expand = true;
                            }
                            if (expand) {
                                project.full_library = true;
                                project.catalog_only.clear();
                                refresh_snapshot(key, project, true, {});
                                // The catalog has already declined the request.
                                // Let a single worker bind the remaining providers.
                                if (project.pending) {
                                    project.pending->requests.push_back(message);
                                    return;
                                }
                            }
                        }
                        if (project.pending) {
                            if (name == "textDocument/signatureHelp") {
                                auto& work = *project.pending;
                                const auto& text = *inputs.at(uri).text();
                                const auto cursor = analysis::text_before_cursor(text, params).size();
                                if (!work.loading_headers && work.call && work.call->first == uri) result = work.call->second.lookup(text, cursor);
                                if (result.is_null() && cancels_stale_requests) {
                                    analysis::signature_preview preview;
                                    result = preview_signature(*project.snapshot, project.startup_sources(), uri, cursor, preview, work.loading_headers);
                                    if (!result.is_null() && !work.loading_headers) work.call.emplace(uri, std::move(preview));
                                }
                            }
                            if (token_request(name)) {
                                const auto& tokens = project.pending->bound_tokens;
                                if (auto it = tokens.find(uri); it != tokens.end())
                                    return send({{"id", id}, {"result", publish_tokens(uri, params, it->second)}});
                            }
                            if (name == "textDocument/completion") {
                                try {
                                    result = preview_completion(project, uri, params, search);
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
                        } else if (name == "jvav/previewFix") {
                            if (!inputs.contains(uri) || !inputs.at(uri).editor) return fail(id, -32801, "Document is not open");
                            auto candidate = std::make_shared<std::string>(*inputs.at(uri).original());
                            const auto& change = params.at("change");
                            analysis::apply_changes(*candidate, json::array{change});
                            document edited{};
                            edited.saved = candidate;
                            std::optional<condition_view> view;
                            if (candidate->contains('#')) {
                                view = source_conditions(uri, *candidate);
                                if (view->selection.masked) {
                                    view->select_line(change.at("range").at("start").at("line").to_number<std::size_t>());
                                    edited.selected = std::make_shared<const std::string>(*view->selection.masked);
                                }
                            }
                            auto issues = project.snapshot->preview_diagnostics(uri, edited);
                            if (view) view->diagnostics(issues, *candidate);
                            result = std::move(issues);
                        } else result = project.snapshot->request(name, params, &search);
                        if (name == "textDocument/codeAction" && result.is_array() && conditions.contains(uri) && inputs.contains(uri) && inputs.at(uri).editor)
                            conditions.at(uri).quick_fixes(result.as_array(), params, *inputs.at(uri).original(), std::string_view(language(mamba::msg::diagnostic_language)) == "zh");
                        if (name.starts_with("textDocument/semanticTokens/") && result.is_object())
                            result = publish_tokens(uri, params, result.at("data").as_array());
                        if (search) {
                            auto& work = start_analysis(project, project.binding_sources(), true);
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
                if (name == "textDocument/completion") return send_completions(id, std::move(result));
                send({ { "id", id }, { "result", std::move(result) } });
            }

            void change_document(const json::value& params, const json::array& changes) {
                if (defer_edit(params, changes)) return;
                std::lock_guard access(compiler);
                finish_pending();
                typing.reset();
                update_editor("textDocument/didChange", params);
                if (!cancels_stale_requests || changes.size() != 1 || identifier_length(changes.front()) != 1) return;
                const auto* range = changes.front().as_object().if_contains("range");
                if (!range || range->at("start") != range->at("end")) return;
                try {
                    prepare_startup_completion(params.at("textDocument"), after_insertion(*range, 1));
                } catch (const std::exception& error) {
                    log_error("startup preview", error);
                }
            }

            void prepare_startup_completion(const json::value& document, const json::value& params) {
                const auto uri = string_from(document.at("uri"));
                const auto file = inputs.find(uri);
                if (file == inputs.end() || !file->second.editor || file->second.editor->version != document.at("version").to_number<std::int64_t>()) return;
                const auto workspace = workspaces.find(scope_for(uri));
                if (workspace == workspaces.end()) return;
                auto& project = workspace->second;
                const auto& work = project.pending;
                if (!work || work->loading_headers || work->preview || !project.sources.contains(uri)) return;
                // Only anticipate the start of a word. Subsequent letters may
                // be handled entirely by the editor's own filtering.
                if (!analysis::preview_prefix(*file->second.text(), params).empty()) return;
                // Cache candidates, not a rendered response. The request may
                // opt into shared imports, or never arrive at all.
                if (auto choices = project.snapshot->startup_completion(project.startup_sources(), uri, params, language))
                    work->first_letter.emplace(project_work::suggestion{uri, params.at("position"), std::move(*choices)});
            }

            void notify(std::string_view name, const json::value& params) {
                if (name == "$/cancelRequest") {
                    const auto& id = params.at("id");
                    // Late cancellations for completed or running requests
                    // must not block reading the next keystroke behind binding.
                    if (queue.cancel(id) || !project_jobs.load()) return;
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
                if (name == "textDocument/didChange") {
                    const auto& changes = params.at("contentChanges").as_array();
                    if (changes.empty()) return;
                    if (changes.back().as_object().contains("range")) {
                        // A keystroke can arrive before the previous revision reaches the compiler.
                        const auto& document = params.at("textDocument");
                        const auto uri = string_from(document.at("uri"));
                        std::string text;
                        if (typing && typing->uri == uri) text = typing->raw_text();
                        else {
                            std::lock_guard access(compiler);
                            const auto file = inputs.find(uri);
                            if (file == inputs.end() || !file->second.editor) return;
                            text = *file->second.original();
                        }
                        analysis::apply_changes(text, changes);
                        json::array full{json::object{{"text", std::move(text)}}};
                        return change_document(json::object{{"textDocument", document}, {"contentChanges", std::move(full)}}, changes);
                    }
                    return change_document(params, changes);
                }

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
                    if (!update_saved_files(params)) return;
                    if (const auto warm = params.try_at_pointer("/preload"); warm && warm->is_string())
                        return refresh_projects(string_from(*warm));
                } else {
                    update_editor(name, params);
                }
                refresh_projects();
            }

            static constexpr std::string_view path_characters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.";

            // Activating an imported module moves the current compiler to
            // the worker. Save just the selected signature before that move,
            // including when the next keystroke supplies the parentheses.
            static std::optional<analysis::signature_preview> activating_call(const analysis& snapshot, const std::string& uri, std::string_view before, std::string_view text) {
                auto cursor = text.size();
                for (auto old = before.size(); old && cursor && before[old - 1] == text[cursor - 1]; --old) --cursor;
                if (!cursor) return {};
                if (text.substr(0, cursor).ends_with("()")) --cursor;
                std::string predicted;
                if (text[cursor - 1] != '(') {
                    if (text[cursor - 1] == '.' || !path_characters.contains(text[cursor - 1])) return {};
                    predicted = text;
                    predicted.insert(cursor, "()");
                    text = predicted;
                    ++cursor;
                }
                analysis::signature_preview preview;
                if (snapshot.edited_signature(uri, text, cursor, preview).is_null()) return {};
                return preview;
            }

            void refresh_edit(const std::string& uri, const source_index& previous, const analysis::token_consumer& on_tokens = {}) {
                const auto& input = inputs.at(uri);
                // Membership can change even for a project which previously
                // excluded this file (entry point or competing platform file).
                if (input.index->entry_point != previous.entry_point || input.index->scope.name != previous.scope.name ||
                    input.index->targets != previous.targets) return refresh_projects();

                const bool imports_changed = previous.scope.imports != input.index->scope.imports ||
                    previous.qualified_namespaces != input.index->qualified_namespaces ||
                    previous.rooted_modules != input.index->rooted_modules ||
                    previous.preview_qualifiers != input.index->preview_qualifiers ||
                    previous.extensions != input.index->extensions ||
                    previous.declares_types != input.index->declares_types ||
                    previous.needs_effect_trace != input.index->needs_effect_trace ||
                    previous.default_hash != input.index->default_hash;
                for (auto& [key, project] : workspaces) {
                    const auto found = project.sources.find(uri);
                    if (found == project.sources.end()) continue;
                    auto& cached = found->second;
                    if (project.pending && project.pending->call && project.pending->call->first != uri) project.pending->call.reset();
                    // An explicit architecture declaration can shadow the
                    // built-in machine even when the imports have not changed.
                    const bool machine_changed = !machine.empty() &&
                        (cached.text()->contains("architecture") || input.text()->contains("architecture"));
                    const bool activating = !cached.index_only && uses_deferred_import(uri, input, project.sources, project.deferred);
                    // Recheck identity when a checkout dependency changes
                    // or the user restores its original bytes.
                    const bool library_edit = cached.project != key.first && uri.contains("/stdlib/");
                    if (!imports_changed && !machine_changed && !library_edit && cached.signatures.constants.empty() && !activating) {
                        cached.saved = input.text();
                        cached.index = input.index;
                        cached.completions = {};
                        if (on_tokens && key == scope_for(uri)) refresh(key, false, on_tokens);
                        else refresh(key, false);
                    } else {
                        std::optional<analysis::signature_preview> call;
                        if (activating && !project.pending && !imports_changed) {
                            try {
                                call = activating_call(*project.snapshot, uri, *cached.text(), *input.text());
                            } catch (const std::exception& error) {
                                log_error("signature preview", error);
                            }
                        }
                        refresh(key);
                        if (call && project.pending) project.pending->call.emplace(uri, std::move(*call));
                    }
                }
            }

            std::set<scope> open_scopes() const {
                std::set<scope> active;
                for (const auto& [uri, input] : inputs)
                    if (input.editor) active.insert(scope_for(uri));
                return active;
            }

            // Navigation can request unopened files from many platform
            // variants without any didClose notifications. Keep the current
            // query's scope until the next miss, plus editors and pending work.
            void release_inactive_workspaces() {
                if (workspaces.empty()) return;
                const auto active = open_scopes();
                std::erase_if(workspaces, [&](const auto& entry) {
                    return !entry.second.pending && !active.contains(entry.first);
                });
            }

            void refresh_projects(std::string_view preload = {}) {
                assign_projects();
                auto active = open_scopes();
                // A cold editor can reuse one real project snapshot. Opening
                // any other project evicts it through normal scope selection.
                if (active.empty() && !preload.empty() && cancels_stale_requests) {
                    const auto it = inputs.find(std::string(preload));
                    if (it != inputs.end() && it->second.saved && !preload.ends_with("/build.jvav"))
                        active.insert(scope_for(it->first));
                }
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

            std::optional<json::value> catalog_names(const workspace& project, const std::string& uri, const json::value& params) const {
                const auto& snapshot = *project.snapshot;
                const auto& text = *project.sources.at(uri).text();
                const auto qualifier = analysis::preview_qualifier(text, params);
                if (qualifier && project.member_providers) {
                    const auto* missing = &*project.member_providers;
                    if (auto request = analysis::member_preview::parse(text, params)) {
                        analysis::member_preview members;
                        if (auto items = members.capture(snapshot, uri, *request, missing)) return items;
                    }
                    if (auto typed = snapshot.edited_member(uri, text, params, missing)) return typed->complete(params);
                }
                std::optional<documents> native;
                switch (snapshot.plan_headers(project.sources, language)) {
                    case analysis::header_plan::load:
                        if (qualifier) return {};
                        native = snapshot.cpp_completion_sources(project.sources, language);
                        if (!native) return {};
                        break;
                    case analysis::header_plan::cached_c:
                        snapshot.attach_c_headers(native.emplace(project.sources));
                        break;
                    case analysis::header_plan::none: break;
                }
                const auto& docs = native ? *native : project.sources;
                if (!qualifier) return snapshot.complete_startup(docs, uri, params, language);
                auto items = snapshot.startup_members(docs, uri, params, *qualifier, language);
                if (!items && snapshot.unknown_receiver(docs, uri, params, *qualifier)) return json::array{};
                return items;
            }

            json::value preview_completion(workspace& project, const std::string& uri, const json::value& params, std::optional<analysis::header_language>& search) {
                auto& work = *project.pending;
                const auto current = inputs.find(uri);
                auto prefix = cancels_stale_requests && current != inputs.end() ? analysis::preview_prefix(*current->second.text(), params) : std::string{};
                auto& preview = work.preview;
                const auto qualifier = cancels_stale_requests && current != inputs.end() ? analysis::preview_qualifier(*current->second.text(), params) : std::nullopt;
                // A dot can follow a still-active identifier preview. Release
                // the old page before choosing the new receiver's provider.
                if (preview && (preview->uri != uri || preview->qualifier != qualifier)) preview.reset();
                if (!preview && qualifier && !work.loading_headers) {
                    if (auto items = project.snapshot->startup_members(project.startup_sources(), uri, params, *qualifier, language)) return std::move(*items);
                }
                if (!preview && !qualifier && work.loading_headers && work.changes.empty() && cancels_stale_requests && current != inputs.end()) {
                    if (auto sources = project.snapshot->cpp_completion_sources(project.sources, language)) {
                        if (auto items = project.snapshot->complete_startup(*sources, uri, params, language)) return std::move(*items);
                    }
                }
                if (!preview && !qualifier && !work.loading_headers && cancels_stale_requests && current != inputs.end()) {
                    // VS Code can retrigger at the same cursor while indexing.
                    // start_analysis invalidates this page on every input change.
                    if (work.first_letter && work.first_letter->uri == uri && work.first_letter->position == params.at("position")) {
                        if (auto items = work.first_letter->choices.complete(params)) return std::move(*items);
                        work.first_letter.reset();
                    }
                    if (auto items = project.snapshot->complete_startup(project.startup_sources(), uri, params, language)) return std::move(*items);
                }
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
                    auto sources = project.sources;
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

            project_work& reserve_analysis(workspace& project) {
                if (!project.pending) {
                    auto preview = project.snapshot->header_preview(language);
                    project.pending = std::make_shared<project_work>(project_jobs);
                    project.pending->snapshot = std::exchange(project.snapshot, std::move(preview));
                }
                return *project.pending;
            }

            project_work& start_analysis(workspace& project, documents sources, bool loading_headers) {
                auto& work = reserve_analysis(project);
                work.awaiting_edit = false;
                auto& preview = work.preview;
                if (preview && (loading_headers || !preview->same_dependencies(sources))) preview.reset();
                work.c_preview.reset();
                work.first_letter.reset();
                work.bound_tokens.clear();
                work.next = std::move(sources);
                work.loading_headers = loading_headers;
                project_ready.notify_one();
                return work;
            }

            // didOpen and the initial workspace scan often deliver exactly
            // the same inputs. Preserve outstanding requests and the worker's
            // publication rights only while every source buffer is unchanged.
            static bool same_warmup(const workspace& project, const documents& sources) {
                const auto& work = *project.pending;
                if (work.awaiting_edit || work.loading_headers || !work.changes.empty() || !work.searches.empty()) return false;
                return std::ranges::equal(project.sources, sources, [](const auto& old, const auto& next) {
                    const auto& a = old.second;
                    const auto& b = next.second;
                    return old.first == next.first && a.text() == b.text() && a.project == b.project &&
                           a.index_only == b.index_only && a.link_imports == b.link_imports && a.signatures.target == b.signatures.target &&
                           a.signatures.effects.data() == b.signatures.effects.data() && a.signatures.constants.data() == b.signatures.constants.data();
                });
            }

            bool needs_workspace_bodies(const workspace& project, const std::string& uri, std::string_view method, const json::value& params) const {
                const auto file = project.sources.find(uri);
                if (file != project.sources.end() && file->second.index_only && inputs.contains(uri)) return true;
                if (method == "textDocument/references" || method == "textDocument/rename") {
                    if (project.snapshot->references_are_local(uri, params.at("position"))) return false;
                } else if (method == "textDocument/codeAction") {
                    // Renaming a reserved declaration can change named calls
                    // in files that have only been indexed for completion.
                    const auto trigger = params.try_at_pointer("/context/triggerKind");
                    const auto diagnostics = params.try_at_pointer("/context/diagnostics");
                    if ((trigger && *trigger == 2) || !diagnostics || !diagnostics->is_array()) return false;
                    if (std::ranges::none_of(diagnostics->as_array(), [&](const auto& item) {
                        const auto code = item.try_at_pointer("/code");
                        const auto start = item.try_at_pointer("/range/start");
                        return code && *code == "reserved-identifier" && start && !project.snapshot->references_are_local(uri, *start);
                    })) return false;
                } else if (method != "callHierarchy/incomingCalls" && method != "textDocument/implementation" && method != "typeHierarchy/subtypes") return false;
                return project.imports_only() || !project.deferred.empty() || std::ranges::any_of(project.sources, [&](const auto& entry) {
                    return entry.second.index_only && inputs.contains(entry.first);
                });
            }

            void refresh(const scope& key, bool rebuild_sources = true, const analysis::token_consumer& on_tokens = {}) {
                try {
                    const auto [it, created] = workspaces.try_emplace(key, language);
                    auto& project = it->second;
                    bool warm_up = created;
                    if (created || rebuild_sources) {
                        if (project.pending) project.pending->call.reset();
                        auto prior_catalog = std::move(project.catalog_only);
                        auto sources = include_library(key, project);
                        if (project.pending && prior_catalog == project.catalog_only && same_warmup(project, sources)) return;
                        // Adding or removing even one provider can invalidate
                        // bindings across the project. Keep the input thread
                        // available for completion while the worker rebinds.
                        if (!created && !project.pending && cancels_stale_requests) {
                            warm_up = !std::ranges::equal(project.sources, sources, [](const auto& prior, const auto& next) {
                                return prior.first == next.first && (!prior.second.index_only || next.second.index_only);
                            });
                        }
                        project.sources = std::move(sources);
                    }
                    refresh_snapshot(key, project, warm_up, on_tokens);
                } catch (const superseded_edit&) {
                    // Only the worker may resume a partially indexed revision.
                    // Keep the incremental session private until the queued
                    // edit supplies its new source, without scheduling stale work.
                    reserve_analysis(workspaces.at(key)).awaiting_edit = true;
                    throw;
                } catch (...) {
                    workspaces.erase(key);
                    throw;
                }
            }

            void refresh_snapshot(const scope& key, workspace& project, bool warm_up, const analysis::token_consumer& on_tokens) {
                std::optional<documents> selected;
                const auto& sources = project.imports_only() ? selected.emplace(project.binding_sources()) : project.sources;
                const bool headers = enable_headers && supports_headers(key.second);
                const auto plan = headers ? project.snapshot->plan_headers(sources, language) : analysis::header_plan::none;
                const bool warming = cancels_stale_requests && (warm_up || (project.pending && !project.pending->loading_headers));
                // A watcher may have invalidated a worker's private environment
                // even though the foreground preview still has the old source.
                const bool native = plan == analysis::header_plan::load ||
                    (plan == analysis::header_plan::cached_c && project.pending &&
                     (project.pending->loading_headers || !project.pending->changes.empty()));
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
                    auto& work = start_analysis(project, sources, native);
                    if (!native && plan == analysis::header_plan::cached_c) {
                        // Promoting a deferred Jvav module need not block calls
                        // against the already generated C declarations.
                        project.snapshot->attach_c_headers(work.c_preview.emplace(project.sources));
                    }
                    return;
                }
                analysis::project_observer observe;
                bool superseded = false;
                if (on_tokens && cancels_stale_requests && workspaces.size() == 1) {
                    observe.publish = [&](analysis::project_phase) {
                        superseded = queue.supersedes(inputs, sources);
                        return !superseded;
                    };
                }
                if (headers) {
                    auto with_headers = sources;
                    if (plan == analysis::header_plan::cached_c) {
                        project.snapshot->attach_c_headers(with_headers);
                        project.snapshot->update(with_headers, {}, on_tokens, observe);
                    } else {
                        project.snapshot->update_with_headers(with_headers, language, header_flags, on_tokens, observe);
                    }
                    if (superseded) throw superseded_edit{};
                    finish_refresh(key, project, with_headers);
                } else {
                    project.snapshot->update(sources, {}, on_tokens, observe);
                    if (superseded) throw superseded_edit{};
                    finish_refresh(key, project, sources);
                }
            }

            void finish_refresh(const scope& key, workspace& project, const documents& sources) {
                auto overrides = architecture_overrides(*project.snapshot, sources);
                if (overrides != project.overridden_modules) {
                    project.overridden_modules = std::move(overrides);
                    return refresh(key);
                }
                std::size_t index = 0;
                for (const auto& [uri, source] : sources) {
                    const auto current = index++;
                    // Inputs and project sources are both in URI order. The
                    // trailing bundled modules cannot have editor buffers.
                    if (inputs.empty() || inputs.rbegin()->first < uri) break;
                    const auto it = inputs.find(uri);
                    if (it == inputs.end() || !it->second.editor || scope_for(uri) != key) continue;
                    auto& editor = *it->second.editor;
                    if (cancels_stale_requests && queue.has_newer_edit(uri, editor.version)) continue;
                    if (test_discovery) {
                        auto tests = project.snapshot->test_cases(current);
                        send({{"method", "jvav/testCases"}, {"params", json::object{{"uri", uri}, {"version", editor.version}, {"tests", std::move(tests)}}}});
                    }
                    publish_diagnostics(uri, it->second, project.snapshot->diagnostics(current));
                }
            }

            void publish_diagnostics(const std::string& uri, document& input, json::array diagnostics) {
                if (auto view = conditions.find(uri); view != conditions.end())
                    view->second.diagnostics(diagnostics, *input.original());
                for (auto& item : diagnostics) {
                    auto& diagnostic = item.as_object();
                    if (auto* tags = diagnostic.if_contains("tags")) {
                        auto& values = tags->as_array();
                        values.erase(std::ranges::remove_if(values, [&](const auto& tag) {
                            return !diagnostic_tags.contains(tag.as_int64());
                        }).begin(), values.end());
                        if (values.empty()) diagnostic.erase("tags");
                    }
                }
                auto& editor = *input.editor;
                if (editor.published && *editor.published == diagnostics) return;
                publish(uri, diagnostics, editor.version);
                editor.published = std::move(diagnostics);
            }

            // Only owned LSP values cross the worker boundary. A replacement
            // job invalidates every earlier phase, including queued deltas.
            bool publish_progress(const scope& key, const std::shared_ptr<project_work>& work, const documents& sources, analysis::project_phase stage, const std::set<std::string, std::less<>>& editors) {
                std::unique_lock lock(compiler);
                auto current = [&] {
                    const auto it = workspaces.find(key);
                    return state == phase::running && it != workspaces.end() && it->second.pending == work && !work->next;
                };
                if (!current()) return false;
                if (architecture_overrides(*work->snapshot, sources) != workspaces.at(key).overridden_modules) return true;
                const bool binding = stage == analysis::project_phase::bound;
                const bool indexed = stage == analysis::project_phase::editors_indexed;
                std::size_t index = 0;
                for (const auto& [uri, source] : sources) {
                    const auto file = index++;
                    if (inputs.empty() || inputs.rbegin()->first < uri) break;
                    if (indexed && !editors.contains(uri)) continue;
                    const auto open = inputs.find(uri);
                    if (open == inputs.end() || !open->second.editor || scope_for(uri) != key) continue;
                    const auto version = open->second.editor->version;
                    lock.unlock();
                    auto tokens = binding ? work->snapshot->bound_tokens(file) : std::nullopt;
                    auto diagnostics = indexed ? work->snapshot->diagnostics(file) : work->snapshot->compiler_diagnostics(file);
                    lock.lock();
                    if (!current()) return false;
                    auto& input = inputs.at(uri);
                    if (!input.editor || input.editor->version != version || queue.has_newer_edit(uri, version)) continue;
                    if (tokens) {
                        auto& data = work->bound_tokens.emplace(uri, std::move(*tokens)).first->second;
                        std::erase_if(work->requests, [&](const auto& request) {
                            if (!token_request(request.at("method").as_string())) return false;
                            const auto& params = request.at("params");
                            if (params.at("textDocument").at("uri").as_string() != uri) return false;
                            send({{"id", request.at("id")}, {"result", publish_tokens(uri, params, data)}});
                            return true;
                        });
                    }
                    // Surface errors early. Keep editor hints until the new name index is ready.
                    if (binding && input.editor->published) continue;
                    if (!indexed && std::ranges::none_of(diagnostics, [](const auto& d) { return d.at("severity") == 1; })) continue;
                    publish_diagnostics(uri, input, std::move(diagnostics));
                }
                return true;
            }

            // The worker has finished Clang but has not started the full bind.
            // Publish only an independent preview, never its compiler state.
            bool publish_c_headers(const scope& key, const std::shared_ptr<project_work>& work) {
                std::lock_guard lock(compiler);
                const auto current = workspaces.find(key);
                if (state != phase::running || current == workspaces.end() || current->second.pending != work || work->next) return false;
                auto& project = current->second;
                project.snapshot = work->snapshot->header_preview(language);
                project.snapshot->attach_c_headers(work->c_preview.emplace(project.sources));
                work->loading_headers = false;
                work->preview.reset();
                work->call.reset();
                // respond() can queue a request again if the preview cannot
                // disambiguate it. Leave semantic queries for the full bind.
                auto waiting = std::exchange(work->requests, {});
                for (auto& request : waiting) {
                    const auto& name = request.at("method").as_string();
                    if (name != "textDocument/signatureHelp" && name != "textDocument/completion") {
                        work->requests.push_back(std::move(request));
                        continue;
                    }
                    try {
                        respond(request.at("id"), name, request);
                    } catch (const std::exception&) {
                        fail(request.at("id"), -32602, "Invalid parameters");
                    }
                }
                return true;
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
#ifdef __APPLE__
                    // An open editor needs this index for interactive requests.
                    // Keep input ahead of its workers and speculative preloads
                    // at utility priority.
                    const bool open = std::ranges::any_of(inputs, [&](const auto& entry) {
                        return entry.second.editor && sources.contains(entry.first) && scope_for(entry.first) == key;
                    });
                    if (open || !work->requests.empty()) pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, -6);
                    else pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
#endif
                    auto changes = std::exchange(work->changes, {});
                    auto searches = std::exchange(work->searches, {});
                    analysis::project_observer observe;
                    if (cancels_stale_requests && work->loading_headers)
                        observe.c_headers_ready = [&] { return publish_c_headers(key, work); };
                    if (cancels_stale_requests && !work->loading_headers) {
                        for (const auto& [uri, input] : inputs) {
                            if (input.editor && sources.contains(uri) && scope_for(uri) == key) observe.editors.insert(uri);
                        }
                        observe.publish = [&](auto stage) { return publish_progress(key, work, sources, stage, observe.editors); };
                    }
                    lock.unlock();
                    try {
                        for (const auto mode : searches) work->snapshot->load_system_paths(mode, language);
                        if (!changes.empty()) work->snapshot->headers_changed(changes, false);
                        if (enable_headers && supports_headers(key.second))
                            work->snapshot->update_with_headers(sources, language, header_flags, {}, observe);
                        else work->snapshot->update(sources, {}, {}, observe);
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

            std::set<std::string_view> architecture_overrides(const analysis& snapshot, const documents& sources) {
                std::set<std::string_view> workspace;
                std::size_t index = 0;
                for (const auto& [uri, input] : sources) {
                    const auto declarations = snapshot.architectures(index++);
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
                return next;
            }

            bool checkout_source(const std::string& uri, const document& source) const {
                const auto base = uri.rfind("/stdlib/");
                if (base == uri.npos || !uri.starts_with("file:")) return false;
                const auto match = library.find("jvav-stdlib:" + uri.substr(base));
                return match != library.end() && match->second.index == source.index;
            }

            void select_diagnostic_sources(documents& sources, const scope& key, const deferred_imports& deferred) const {
                const auto& [project, targets] = key;
                // Keep the complete declaration space for auto-imports. Only
                // bind ordinary bodies reachable from a diagnostic root.
                std::map<std::string_view, std::vector<document*>> modules;
                std::vector<document*> extensions;
                std::vector<const source_index*> pending;
                std::map<std::string_view, std::vector<const source_index*>> bundled_modules;
                std::map<std::string_view, std::vector<const source_index*>> producers;
                // A named editor resolves ordinary calls only in its own
                // namespace and imports. The unnamed namespace and additional
                // runtime modules follow the same reachability rules. Keep
                // replacements of a bundled namespace live for all callers.
                std::unordered_set<std::string_view> open_modules;
                for (const auto& [uri, source] : sources)
                    if (inputs.at(uri).editor && !source.index->scope.name.empty()) open_modules.insert(source.index->scope.name);
                std::unordered_set<std::string_view> bundled_names;
                if (!open_modules.empty()) {
                    for (const auto& [uri, file] : library)
                        if (file.targets & targets) bundled_names.insert(file.index->scope.name);
                }
                bool has_checkout = false;
                for (auto& [uri, source] : sources) {
                    const auto& index = *source.index;
                    const auto& name = index.scope.name;
                    // Even inside the standard library project, an unopened
                    // checkout file can supply declarations until a live
                    // module reaches it. Edited replacements stay roots.
                    const bool standard = name == "std" || name.starts_with("std.");
                    const bool checkout = standard && checkout_source(uri, source);
                    const bool root = open_modules.empty() ? name.empty() || standard : bundled_names.contains(name);
                    if (inputs.at(uri).editor || (!checkout && (index.extensions || root))) {
                        pending.push_back(&index);
                    } else {
                        // Callers can instantiate templates in the open module.
                        // An erased await or generator can also resume a producer
                        // from any module in this project. Follow reverse edges
                        // only while the corresponding module is live.
                        if (source.project == project && (standard || name.empty())) {
                            for (const auto& import : index.scope.imports)
                                if (import == mamba::library_roles::frame_awaitable.space || import == mamba::library_roles::frame_coroutine.space || open_modules.contains(import))
                                    producers[import].push_back(&index);
                            for (const auto& module : index.qualified_namespaces)
                                if (open_modules.contains(module)) producers[module].push_back(&index);
                        }
                        auto& providers = modules[name];
                        if (checkout && uri.ends_with(".extension.jvav")) extensions.push_back(&source);
                        else providers.push_back(&source);
                        source.index_only = true;
                        has_checkout |= checkout;
                    }
                }
                // In a partial checkout a bundled dependency can lead back
                // to a workspace provider. Follow those edges as well.
                std::unordered_set<const source_index*> preindexed;
                if (has_checkout) {
                    for (const auto& [uri, file] : library) {
                        preindexed.insert(file.index.get());
                        if ((file.targets & targets) && !modules.contains(file.index->scope.name) && !file.path.ends_with(".extension.jvav"))
                            bundled_modules[file.index->scope.name].push_back(file.index.get());
                    }
                }
                std::set<std::string_view> active;
                const auto activate = [&](std::string_view name) {
                    if (!extensions.empty() && !active.insert(name).second) return;
                    if (const auto it = producers.find(name); it != producers.end()) {
                        pending.insert(pending.end(), it->second.begin(), it->second.end());
                        producers.erase(it);
                    }
                    if (const auto it = bundled_modules.find(name); it != bundled_modules.end()) {
                        pending.insert(pending.end(), it->second.begin(), it->second.end());
                        bundled_modules.erase(it);
                    }
                    const auto found = modules.find(name);
                    if (found == modules.end()) return;
                    for (auto* source : found->second) {
                        source->index_only = false;
                        pending.push_back(source->index.get());
                    }
                    modules.erase(found);
                };
                while (!pending.empty() && (!modules.empty() || !extensions.empty())) {
                    const auto& index = *pending.back();
                    pending.pop_back();
                    activate(index.scope.name);
                    // Match the bundled dependency graph for identical files.
                    // In std.io.file.file_error the parent std.io is not an
                    // additional dependency of the file that imports std.io.file.
                    if (preindexed.contains(&index)) {
                        for (const auto& name : index.scope.imports) activate(name);
                        for (const auto& name : index.rooted_modules) activate(name);
                        continue;
                    }
                    for (const auto& name : index.scope.imports)
                        if (!deferred.contains(name)) activate(name);
                    for (const auto& name : index.preview_qualifiers) activate(name);
                    for (const auto& name : index.qualified_namespaces) activate(name);
                    if (index.default_hash) activate(mamba::library_roles::hash_fields);
                }
                // As in standard_library_for, a specialization joins only
                // when both sides are already in use. It cannot import the
                // other side just because the library is visible as files.
                for (auto* source : extensions) {
                    const auto& scope = source->index->scope;
                    if (active.contains(scope.name) && std::ranges::all_of(scope.imports, [&](const auto& name) { return active.contains(name); }))
                        source->index_only = false;
                }
            }

            // A standalone name or a partially typed member path can be
            // resolved from declarations. Don't promote the whole library
            // between typing the receiver and asking for its members.
            static bool standalone_path(std::string_view text, std::size_t offset) {
                if (offset && text[offset - 1] == '.') return false;
                const auto end = text.find_first_not_of(path_characters, offset);
                const auto before = text.substr(0, offset).find_last_not_of(" \t");
                if (before != text.npos && !std::string_view("\r\n{;").contains(text[before])) {
                    const auto start = text.find_last_not_of(path_characters, before) + 1;
                    if (text.substr(start, before + 1 - start) != "await") return false;
                }
                const auto after = text.find_first_not_of(" \t", end);
                return after == text.npos || std::string_view("\r\n}").contains(text[after]);
            }

            // A complete qualified call can use the same declaration snapshot
            // as the preceding dot. An explicit specialization needs real bodies.
            static bool has_call_summary(std::string_view text, std::size_t offset, const deferred_module& module, const source_index& index) {
                if (module.calls.empty()) return false;
                const auto start = text.find_last_not_of(path_characters, offset) + 1;
                const auto end = text.find_first_not_of(path_characters, offset);
                const auto path = text.substr(start, end - start);
                const auto after = text.find_first_not_of(" \t\r\n", end);
                if (after != text.npos && text[after] == '<') return false;
                if (!path.ends_with('.')) return std::ranges::binary_search(module.calls, path, {}, &summarized_call::path);
                // A keyword on the next line (often return) cannot complete
                // the path. An actual member, even after trivia, needs its
                // own summary. The lexer already distinguished the two.
                const auto& uses = *index.import_uses;
                const auto next = std::ranges::lower_bound(uses, end, {}, [](const auto& use) { return use.name.offset; });
                using role = source_index::import_use::role;
                if (next != uses.end() && (next->kind == role::member || next->kind == role::member_value)) return false;
                const auto entry = std::ranges::lower_bound(module.calls, path, {}, &summarized_call::path);
                return (entry != module.calls.end() && entry->path.starts_with(path)) ||
                       std::ranges::binary_search(module.calls, path.substr(0, path.size() - 1), {}, &summarized_call::path);
            }

            // The index emits ".name" only when every method, extension
            // and free function of that name has a checked summary.
            static bool has_member_summary(std::string_view text, const source_index::import_use& use, const deferred_module& module) {
                using role = source_index::import_use::role;
                if (module.calls.empty() || (use.kind != role::member && use.kind != role::member_value)) return false;
                const auto [offset, length] = use.name;
                if (!offset || text[offset - 1] != '.' || module.accessors.contains(use.name.text(text))) return false;
                if (use.kind == role::member) {
                    const auto next = text.find_first_not_of(" \t\r\n", offset + length);
                    if (next == text.npos || text[next] != '(') return false;
                }
                return std::ranges::binary_search(module.calls, text.substr(offset - 1, length + 1), {}, &summarized_call::path);
            }

            // Names like create or text also occur on unrelated receivers.
            // Require a unique, unshadowed root and a known path in the catalog.
            static bool indexed_receiver_path(const std::string& uri, const document& source, const documents& sources, const deferred_imports& deferred, std::size_t offset) {
                const auto& text = *source.text();
                const auto start = text.find_last_not_of(path_characters, offset) + 1;
                const auto end = text.find_first_not_of(path_characters, offset);
                const auto path = std::string_view(text).substr(start, end - start);
                const auto dot = path.find('.');
                if (dot == path.npos || !dot) return false;
                const auto before = std::string_view(text).substr(0, start).find_last_not_of(" \t\r\n");
                if (before != text.npos && (text[before] == '.' || (before && text[before] == ':' && text[before - 1] == ':'))) return false;
                const auto root = path.substr(0, dot);
                const auto member = path.substr(dot + 1);
                const auto after = text.find_first_not_of(" \t\r\n", end);
                if (after != text.npos && text[after] == '<') return false;
                const auto& index = *source.index;
                bool ambiguous = false;
                if (!index.scope.imported_namespace(root, ambiguous).empty() || ambiguous) return false;
                const auto visible = [&](std::string_view name) { return name == index.scope.name || std::ranges::contains(index.scope.imports, name); };
                const deferred_module* owner = nullptr;
                for (const auto& [name, module] : deferred) {
                    if (!module.names.contains(root) || !visible(name)) continue;
                    if (owner || module.calls.empty()) return false;
                    owner = &module;
                }
                if (!owner) return false;
                const auto checked = has_call_summary(text, offset, *owner, index);
                if (index.declares_types || index.extensions) {
                    // A new overload can change a receiver call. Keep only
                    // the unshadowed prefix and checked static factory here.
                    if (!checked || (!member.empty() && (!owner->static_receivers.contains(root) || after == text.npos || text[after] != '('))) return false;
                } else if (!checked) {
                    if (member.empty() && after != text.npos && path_characters.contains(text[after])) return false;
                    // A misspelled static member cannot acquire a definition by
                    // binding bodies. Keep real unsummarized calls on the full path.
                    if (!owner->static_receivers.contains(root) || member.contains('.')) return false;
                    if (!member.empty() && std::ranges::any_of(owner->implementations, [&](auto code) { return code.contains(member); })) return false;
                }
                for (const auto& use : *index.import_uses) {
                    if (use.kind == source_index::import_use::role::type_name || use.name.text(text) != root) continue;
                    const auto next = use.name.offset + use.name.length;
                    if (next >= text.size() || text[next] != '.') return false;
                }
                for (const auto& [other, input] : sources) {
                    if (other == uri || other.starts_with("jvav-stdlib:") || !visible(input.index->scope.name)) continue;
                    if (input.text()->contains(root)) return false;
                }
                return true;
            }

            static bool uses_import(const std::string& uri, const document& source, const documents& sources, const deferred_imports& deferred, const deferred_imports::value_type& library) {
                const auto& index = *source.index;
                const auto& [name, module] = library;
                if (index.qualified_namespaces.contains(name) || index.rooted_modules.contains(name)) return true;
                if (!std::ranges::contains(index.scope.imports, name)) return false;
                if (!index.import_uses) return true;
                const auto& text = *source.text();
                return std::ranges::any_of(*index.import_uses, [&](const auto& use) {
                    // Member names do not introduce unqualified bindings.
                    // A local called response cannot select a response() method.
                    const auto word = use.name.text(text);
                    using role = source_index::import_use::role;
                    if (use.kind == role::declaration || (use.kind == role::type_name && !index.needs_effect_trace)) return false;
                    if (!module.names.contains(word)) {
                        // A field read such as path.text cannot call a method
                        // named text() in an unrelated imported module.
                        if (use.kind != role::member && use.kind != role::member_value) return false;
                        if (!module.members.contains(word) && (use.kind == role::member_value || !module.methods.contains(word))) return false;
                        // A standalone partial name such as client.get does
                        // not invoke a static or extension method. An accessor
                        // can run without parentheses and still needs effects.
                        if (use.kind == role::member_value && !module.accessors.contains(word)) {
                            const auto start = text.find_last_not_of(path_characters, use.name.offset) + 1;
                            if (standalone_path(text, start)) return false;
                        }
                    }
                    if (has_member_summary(text, use, module)) return false;
                    // User types and extensions can change overload selection
                    // in a referenced module. Unrelated imports stay deferred.
                    if ((index.declares_types || index.extensions) && use.kind != role::literal_call) {
                        // A declaration provider retains template bodies. For
                        // a purely variadic group, Mamba still selects the
                        // overload and binds it with the caller's actual types.
                        if (use.kind == role::name && !module.calls.empty()) {
                            const auto next = text.find_first_not_of(" \t\r\n", use.name.offset + use.name.length);
                            if (next != text.npos && text[next] == '(') {
                                const auto call = std::ranges::lower_bound(module.calls, word, {}, &summarized_call::path);
                                if (call != module.calls.end() && call->path == word && call->variadic) return false;
                            }
                        }
                        return !indexed_receiver_path(uri, source, sources, deferred, use.name.offset);
                    }
                    // A coroutine result type needs the class declaration, not
                    // the scheduler, cancellation and channel implementations.
                    if (use.kind == role::result_type && name == mamba::library_roles::frame_awaitable.space && word == mamba::library_roles::frame_awaitable.name && !index.needs_effect_trace) return false;
                    return !standalone_path(text, use.name.offset) && !has_call_summary(text, use.name.offset, module, index) &&
                           !indexed_receiver_path(uri, source, sources, deferred, use.name.offset);
                });
            }

            static bool uses_deferred_import(const std::string& uri, const document& source, const documents& sources, const deferred_imports& deferred) {
                return std::ranges::any_of(deferred, [&](const auto& entry) { return uses_import(uri, source, sources, deferred, entry); });
            }

            // Remove only unused root edges. A dependency reached through
            // another library still follows the entire platform-specific graph.
            deferred_imports unused_imports(const documents& sources, const workspace& state, const scope& key, const source_variants& modules) const {
                deferred_imports candidates;
                const auto& [project, targets] = key;
                if (!cancels_stale_requests || state.full_workspace || !machine.empty() || std::has_single_bit(targets) ||
                    !state.overridden_modules.empty()) return candidates;
                std::set<std::string_view> replacements;
                std::set<std::string_view> checkout_modules;
                std::set<const source_index*> checkout_files;
                for (const auto& [uri, input] : sources) {
                    const auto& scope = input.index->scope;
                    if (scope.name == "std" || scope.name.starts_with("std.")) {
                        // Native runtime sources in a checkout can declare
                        // extra namespaces without replacing a bundled module.
                        if (input.project != project && checkout_source(uri, input)) {
                            checkout_modules.insert(scope.name);
                            checkout_files.insert(input.index.get());
                        } else {
                            replacements.insert(scope.name);
                        }
                        continue;
                    }
                    for (const auto& name : scope.imports)
                        if (name.starts_with("std.")) candidates.try_emplace(name);
                }
                if (candidates.empty()) return {};
                for (const auto& [uri, file] : library) {
                    if (!(file.targets & targets)) continue;
                    // A partially checked out namespace replaces the entire
                    // bundled module. Its missing files can change even the
                    // effects of calls declared in other namespaces.
                    const auto& name = file.index->scope.name;
                    if (replacements.contains(name)) return {};
                    // Match include_library: an excluded platform's extern-only
                    // file cannot force the chosen implementation to bind.
                    if (!modules.includes(name, file.targets & targets)) continue;
                    if (checkout_modules.contains(name) && !checkout_files.contains(file.index.get())) return {};
                    const auto candidate = candidates.find(name);
                    if (candidate == candidates.end()) continue;
                    // Generated headers have no ordinary bodies to defer.
                    if (!file.signatures.constants.empty() || file.signatures.static_imports_only || file.completions.labels.empty()) {
                        candidates.erase(candidate);
                        continue;
                    }
                    auto& module = candidate->second;
                    module.implementations.push_back(file.original);
                    for (const auto& page : file.completions.members) {
                        if (page.receiver.ends_with("()") && (page.targets & targets))
                            module.static_receivers.insert(page.receiver.substr(0, page.receiver.find('.')));
                    }
                    for (const auto& item : file.completions.names) module.names.insert(file.completions.labels.substr(item.label, item.length));
                    for (const auto& fn : file.signatures.entries) {
                        (fn.requires_call ? module.methods : module.members).insert(fn.name);
                        if (fn.accessor) module.accessors.insert(fn.name);
                    }
                }
#ifdef JVAV_BUNDLED_INDEX
                // Contracts need the actual chain of calls explaining a
                // violation. Summaries only retain its terminal effects.
                if (targets == all_targets) {
                    std::set<std::string_view> trace;
                    bool trace_project = false;
                    for (const auto& [uri, file] : sources) {
                        const auto& index = *file.index;
                        if (!index.needs_effect_trace || index.scope.name.starts_with("std.")) continue;
                        if (file.project == project) {
                            trace_project = true;
                            break;
                        }
                        // A separate dependency (e.g. the checkout runtime)
                        // cannot call back into the editor project.
                        trace.insert(index.scope.imports.begin(), index.scope.imports.end());
                    }
                    if (!trace_project) {
                        // The generated paths are ordered by namespace and spelling.
                        // Use only the ranges visible to this document.
                        for (auto& [name, module] : candidates) {
                            if (trace.contains(name)) continue;
                            module.calls = std::ranges::equal_range(bundled::calls, std::string_view(name), {}, &summarized_call::space);
                        }
                    }
                }
#endif
                // An activated module stays warm across backspaces.
                for (const auto& [uri, file] : state.sources)
                    if (!file.index_only && file.index) candidates.erase(file.index->scope.name);
                std::erase_if(candidates, [&](const auto& entry) {
                    return entry.second.names.empty() || std::ranges::any_of(sources, [&](const auto& pair) {
                        const auto& source = pair.second;
                        return !source.index->scope.name.starts_with("std.") && uses_import(pair.first, source, sources, candidates, entry);
                    });
                });
                return candidates;
            }

            enum class library_use { linked, declarations, members };

            std::set<std::string_view> linked_library(const documents& sources, unsigned targets, const deferred_imports& deferred, library_use use = library_use::linked) const {
                const bool declarations = use != library_use::linked;
                std::set<std::string_view> linked;
                if (std::has_single_bit(targets)) {
                    std::vector<std::string_view> texts;
                    for (const auto& [uri, input] : sources)
                        if (!input.index_only) texts.push_back(*input.text());
                    const auto platform = static_cast<mamba::source_target>(std::countr_zero(targets));
                    for (const auto& file : mamba::standard_library_for(texts, machine, platform)) linked.insert(file.path);
                    return linked;
                }

                // Same closure as standard_library_for on each platform, using
                // the scopes already indexed by the editor. Carry platform
                // bits along edges so unrelated variants cannot enable one
                // another's extensions.
                std::multimap<std::string_view, const library_document*> modules;
                for (const auto& [uri, file] : library)
                    if (file.targets & targets) modules.emplace(file.index->scope.name, &file);
                std::map<std::string_view, unsigned> provided;
                std::vector<std::pair<std::string_view, unsigned>> pending;
                for (const auto& [uri, input] : sources) {
                    const auto& scope = input.index->scope;
                    if (!scope.name.empty()) provided[scope.name] = targets;
                    if (input.index_only && !declarations) continue;
                    if (declarations)
                        for (const auto& name : input.index->qualified_namespaces) pending.emplace_back(name, targets);
                    for (const auto& name : scope.imports)
                        if (!deferred.contains(name)) pending.emplace_back(name, targets);
                    for (const auto& name : input.index->rooted_modules) pending.emplace_back(name, targets);
                    if (input.index->default_hash) pending.emplace_back(mamba::library_roles::hash_fields, targets);
                }
#ifdef JVAV_BUNDLED_INDEX
                if (use == library_use::members)
                    for (auto name : bundled::receiver_modules) pending.emplace_back(name, targets);
#endif
                std::map<const library_document*, unsigned> extensions;
                while (!pending.empty()) {
                    const auto [name, requested] = pending.back();
                    pending.pop_back();
                    auto& seen = provided[name];
                    const auto fresh = requested & ~seen;
                    if (!fresh) continue;
                    seen |= fresh;
                    const auto [first, last] = modules.equal_range(name);
                    for (auto it = first; it != last; ++it) {
                        const auto* file = it->second;
                        const auto available = fresh & file->targets;
                        if (!available) continue;
                        if (file->path.ends_with(".extension.jvav") && !declarations) {
                            extensions[file] |= available;
                            continue;
                        }
                        linked.insert(file->path);
                        for (const auto& dependency : file->index->scope.imports) pending.emplace_back(dependency, available);
                        for (const auto& dependency : file->index->rooted_modules) pending.emplace_back(dependency, available);
                        if (declarations)
                            for (const auto& dependency : file->index->qualified_namespaces) pending.emplace_back(dependency, available);
                    }
                }
                for (auto [file, available] : extensions) {
                    for (const auto& dependency : file->index->scope.imports) available &= provided[dependency];
                    if (available) linked.insert(file->path);
                }
                return linked;
            }

            documents include_library(const scope& key, workspace& state) {
                auto provided = state.overridden_modules;
                const auto& [project, targets] = key;
                const auto* owner = folder_for(project);
                const std::set<std::string>* members = nullptr;
                if (owner) {
                    const auto it = owner->project_files.find(project);
                    if (it != owner->project_files.end()) members = &it->second;
                }
                documents sources;
                source_variants variants(targets);
                for (const auto& [uri, input] : inputs) {
                    if (uri != project && (uri.ends_with("/build.jvav") || project.ends_with("/build.jvav"))) continue;
                    if (members) {
                        if (!members->contains(uri)) continue;
                    } else if (input.project != project && (!owner || !std::ranges::any_of(owner->dependencies,
                        [&](const auto& root) { return contains_uri(root, uri); }))) continue;
                    const auto available = input.index->targets & targets;
                    if (!available) continue;
                    variants.offer(input.index->scope.name, available);
                    auto& source = sources[uri];
                    source.saved = input.text();
                    source.index = input.index;
                    source.project = project;
                    if (owner) {
                        for (const auto& root : owner->dependencies)
                            if (contains_uri(root, uri) && (source.project == project || root.size() > source.project.size())) source.project = root;
                    }
                }
                if (!std::has_single_bit(targets)) {
                    std::erase_if(sources, [&](const auto& entry) {
                        const auto& source = entry.second;
                        return !variants.includes(source.index->scope.name, source.index->targets & targets);
                    });
                }
                source_variants modules(targets);
                for (auto& [uri, file] : library) {
                    if (!(file.targets & targets)) continue;
                    index_library_source(uri, file);
                    modules.offer(file.index->scope.name, file.targets & targets);
                }
                state.deferred = unused_imports(sources, state, key, modules);
                if (cancels_stale_requests && !state.full_workspace && machine.empty()) select_diagnostic_sources(sources, key, state.deferred);
                std::set<std::string_view> qualified;
                std::map<std::string_view, std::size_t> providers;
                for (const auto& [path, source] : sources) {
                    if (!source.index->scope.name.empty()) {
                        provided.insert(source.index->scope.name);
                        ++providers[source.index->scope.name];
                    }
                    if (source.index_only) continue;
                    state.deferred.erase(source.index->scope.name);
                    const auto& names = source.index->qualified_namespaces;
                    qualified.insert(names.begin(), names.end());
                }
                const auto linked = linked_library(sources, targets, state.deferred);
                // Body demand and linkage are independent. In particular,
                // an unused import can conflict with a definition in main.
                const auto imports = state.deferred.empty() ? std::set<std::string_view>{} : linked_library(sources, targets, {});
                // Project replacements can change inferred contracts even
                // in other modules. Use the live binder for that configuration.
                const bool overridden = !provided.empty() && std::ranges::any_of(library, [&](const auto& entry) {
                    const auto& file = entry.second;
                    const auto available = file.targets & targets;
                    return available && provided.contains(file.index->scope.name) && modules.includes(file.index->scope.name, available);
                });
                state.catalog_only.clear();
#ifdef JVAV_BUNDLED_INDEX
                // Keep declarations needed by unopened user libraries and by
                // qualified names even when those modules are not linked.
                const bool scoped = cancels_stale_requests && !overridden && !state.full_workspace && !state.full_library &&
                    machine.empty() && targets == all_targets && project != "jvav-stdlib:" && !sources.empty();
                // A static factory can introduce a receiver at the first dot.
                // Keep its extension providers stable across that body edit.
                const bool members_needed = scoped && ((state.member_providers && state.member_providers->generic_providers_bound) ||
                    std::ranges::any_of(state.deferred, [](const auto& entry) { return !entry.second.static_receivers.empty(); }) ||
                    std::ranges::any_of(sources, [](const auto& entry) {
                        const auto& source = entry.second;
                        const auto& index = *source.index;
                        return !source.index_only && (index.declares_types || index.extensions || !index.preview_qualifiers.empty());
                    }));
                state.member_providers.reset();
                if (scoped) state.member_providers.emplace().generic_providers_bound = members_needed;
                const auto required_files = scoped ? linked_library(sources, targets, {}, members_needed ? library_use::members : library_use::declarations) : std::set<std::string_view>{};
#endif
                for (auto& [uri, file] : library) {
                    const auto available = file.targets & targets;
                    if (!available || !modules.includes(file.index->scope.name, available) || provided.contains(file.index->scope.name)) continue;
                    auto& source = sources[uri];
                    source.index = file.index;
                    source.project = "$std";
                    source.index_only = !linked.contains(file.path);
                    source.link_imports = source.index_only && imports.contains(file.path);
                    if (!source.index_only) state.deferred.erase(file.index->scope.name);
#ifdef JVAV_BUNDLED_INDEX
                    // Looking up a name does not require skipping its body.
                    // A qualified reference can still need full binding.
                    if (scoped && source.index_only && !source.link_imports && !required_files.contains(file.path)) {
                        state.catalog_only.insert(uri);
                        state.member_providers->namespaces.insert(mamba::short_name(file.index->scope.name));
                        state.member_providers->files.insert(uri);
                    }
                    source.completions = file.completions;
                    source.completions.target = available & -available;
                    if (!overridden && project != "jvav-stdlib:" && !(source.index_only && qualified.contains(file.index->scope.name))) {
                        source.signatures = file.signatures;
                        source.signatures.target = available;
                        if (!source.index_only) source.signatures.constants = {};
                    }
#endif
                    source.saved = source.signatures.constants.empty() ? file.full_text() : file.declaration_text();
                }
#ifdef JVAV_BUNDLED_INDEX
                if (scoped) {
                    state.member_providers->functions = bundled::dot_overloads;
                    state.member_providers->extensions = bundled::builtin_extensions;
                    for (const auto& [name, uri] : bundled::record_parameters)
                        if (state.catalog_only.contains(uri)) state.member_providers->records.insert(name);
                }
#endif
                // A checkout may contain the same large generated headers as
                // the bundle. Keep workspace URIs, and only omit independent
                // constants while the header is unopened and unreferenced.
                std::set<std::string_view> referenced;
                if (overridden) {
                    for (const auto& [path, source] : sources) {
                        const auto& scope = source.index->scope;
                        referenced.insert(scope.imports.begin(), scope.imports.end());
                        for (const auto& name : source.index->qualified_namespaces)
                            if (name != scope.name) referenced.insert(name);
                    }
                }
                for (auto& [uri, source] : sources) {
                    if (overridden) {
                        source.signatures = {};
                        // A checkout may use the same library through file:
                        // URIs. Never reuse labels from a different revision.
                        const auto base = uri.rfind("/stdlib/");
                        if (uri.starts_with("file:") && base != uri.npos) {
                            const auto found = library.find("jvav-stdlib:" + uri.substr(base));
                            // In the owning project only reuse completion rows.
                            // A shared lexical index proves the saved bytes match.
                            // Open editors and modified files keep their live names.
                            if (source.project == project && found != library.end() && found->second.index == source.index) {
                                const auto available = found->second.targets & targets;
                                source.completions = found->second.completions;
                                source.completions.target = available & -available;
                            } else if (source.project != project && found != library.end() && found->second.original == *source.text()) {
                                // Keep the file URI for navigation, and the
                                // standard module for compiler rules such as
                                // literal separators in scan(val a, "+", val b).
                                source.project = "$std";
                                const auto available = found->second.targets & targets;
                                source.completions = found->second.completions;
                                source.completions.target = available & -available;
                                // Reuse rejection sets even for an active checkout
                                // provider, without replacing its live signatures.
                                source.signatures.exclusions = found->second.signatures.exclusions;
                                if (state.deferred.contains(source.index->scope.name)) {
                                    source.signatures = found->second.signatures;
                                    source.signatures.constants = {};
                                }
                                source.signatures.target = available;
                            }
                        }
                    }
                    if (!source.signatures.exclusions.empty())
                        source.signatures.record_target = targets == all_targets ? editor_providers : targets;
                    if (!source.signatures.effects.empty()) {
                        const auto deferred = state.deferred.find(source.index->scope.name);
                        if (!source.index_only || deferred == state.deferred.end() || deferred->second.calls.empty()) source.signatures.effects = {};
                    }
                    if (overridden && source.index_only && uri.starts_with("file:") &&
                        (uri.contains("/headers/") || uri.contains("/windows/wdk/"))) {
                        const auto& name = source.index->scope.name;
                        const auto base = uri.rfind("/stdlib/system/");
                        if (base == uri.npos || providers[name] != 1 || referenced.contains(name)) continue;
                        const auto catalog = library.find("jvav-stdlib:" + uri.substr(base));
                        if (catalog == library.end() || catalog->second.signatures.constants.empty() || catalog->second.original != *source.text()) continue;
                        source.signatures.constants = catalog->second.signatures.constants;
                        source.signatures.original = catalog->second.original;
                        source.signatures.static_imports_only = catalog->second.signatures.static_imports_only;
                        source.saved = catalog->second.declaration_text();
                    }
                }
                return sources;
            }

            unsigned scope_targets(const std::string& uri, unsigned available) const {
                const bool script = uri.ends_with("/build.jvav");
                if (!script && machine.empty()) return available;
                const auto preferred = target_bit(script ? mamba::native_source_target() : mamba::source_target_for(machine));
                if (!available || (available & preferred)) return preferred;
                const auto host = target_bit(mamba::native_source_target());
                return (available & host) ? host : available & -available;
            }

            static void select_source(document& input, const condition_view& view) {
                input.selected = std::make_shared<const std::string>(*view.selection.masked);
                input.index = index_source(*input.selected, view.targets);
            }

            bool index_checkout_source(const std::string& uri, document& input) {
                // Reuse the catalog's selected bytes and target mask only for
                // an unchanged checkout. Keep the saved file with its directives.
                if (input.editor || !uri.starts_with("file:")) return false;
                const auto base = uri.rfind("/stdlib/");
                if (base == uri.npos) return false;
                const auto match = library.find("jvav-stdlib:" + uri.substr(base));
                if (match == library.end()) return false;
                auto& file = match->second;
                if (file.source.condition.empty() ? file.original != *input.saved : file.source.original_text() != *input.saved) return false;
                index_library_source(match->first, file);
                input.index = file.index;
                if (file.source.condition.empty()) input.saved = file.full_text();
                else input.selected = file.full_text();
                return true;
            }

            condition_view source_conditions(const std::string& uri, std::string_view raw) const {
                const bool script = uri.ends_with("/build.jvav");
                std::optional<std::string_view> target;
                mamba::definitions flags;
                if (script) target = std::string_view{};
                else {
                    if (!machine.empty()) target = machine;
                    flags.insert(editor_flags.begin(), editor_flags.end());
                    if (const auto it = package_flags.find(uri); it != package_flags.end())
                        flags.insert(it->second.begin(), it->second.end());
                }
                return condition_view(raw, std::move(flags), target, !script && release, language);
            }

            void index_input(const std::string& uri, document& input, std::optional<std::size_t> edited = {}) {
                const auto& raw = *input.original();
                input.selected.reset();
                const auto existing = conditions.find(uri);
                const bool previous = existing != conditions.end();
                if (index_checkout_source(uri, input)) {
                    if (previous) conditions.erase(existing);
                    return;
                }
                if (previous && edited && existing->second.update_body(raw, *edited)) {
                    select_source(input, existing->second);
                } else if (raw.contains('#')) {
                    if (previous) conditions.erase(existing);
                    auto& view = conditions.emplace(uri, source_conditions(uri, raw)).first->second;
                    if (view.selection.masked) {
                        if (edited) view.select_line(std::ranges::upper_bound(view.starts, *edited) - view.starts.begin() - 1);
                        select_source(input, view);
                    } else conditions.erase(uri);
                } else if (previous) conditions.erase(existing);
                if (!input.selected) input.index = index_source(raw);
                if (inactive_regions && input.editor && (previous || input.selected)) {
                    json::array ranges;
                    if (input.selected)
                        for (auto range : conditions.at(uri).inactive) ranges.emplace_back(json::array{range.first, range.end});
                    send({{"method", "jvav/inactiveRegions"}, {"params", json::object{{"uri", uri}, {"version", input.editor->version}, {"ranges", std::move(ranges)}}}});
                }
            }

            void update_editor(std::string_view name, const json::value& params, const analysis::token_consumer& on_tokens = {}) {
                const auto& item = params.at("textDocument");
                const auto uri = string_from(item.at("uri"));
                if (uri.starts_with("jvav-stdlib:")) return;
                if (name == "textDocument/didClose") {
                    {
                        std::lock_guard lock(token_mutex);
                        token_history.erase(uri);
                    }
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
                const auto previous = input.index;
                std::optional<std::size_t> edited;
                if (input.editor && machine.empty() && text.contains('#'))
                    edited = std::ranges::mismatch(text, *input.original()).in1 - text.begin();
                input.editor = buffer{ std::make_shared<const std::string>(std::move(text)), version, std::nullopt };
                index_input(uri, input, edited);
                if (name == "textDocument/didChange") refresh_edit(uri, *previous, on_tokens);
            }

            // VS Code reads workspace files through its filesystem provider.
            // A disk update must never overwrite an unsaved editor buffer.
            bool update_saved_files(const json::value& params) {
                // The JSON message owns these views until the scan finishes.
                // Keep unchanged buffers and their lexical indexes across scans.
                std::map<std::string, std::optional<std::string_view>> changes;
                const bool reset = params.at("reset").as_bool();
                decltype(package_flags) flags;
                bool changed = false;
                for (const auto& file : params.at("files").as_array()) {
                    const auto uri = string_from(file.at("uri"));
                    if (uri.starts_with("jvav-stdlib:")) continue;
                    if (const auto* values = file.as_object().if_contains("defines")) flags[uri] = editor_definitions(*values);
                    const auto* value = file.as_object().if_contains("text");
                    changes[uri] = value ? std::optional<std::string_view>(value->as_string()) : std::nullopt;
                }
                if (reset) {
                    if (const auto* roots = params.as_object().if_contains("folders")) {
                        auto next = read_folders(roots->as_array());
                        changed = next != folders;
                        folders = std::move(next);
                    }
                    for (auto& [uri, input] : inputs) {
                        if (!input.saved || changes.contains(uri)) continue;
                        input.saved.reset();
                        changed = true;
                    }
                    if (params.as_object().contains("preload") && workspaces.empty()) changed = true;
                }
                const bool defines_changed = reset ? flags != package_flags : !flags.empty();
                if (reset) package_flags = std::move(flags);
                else for (auto& [uri, values] : flags) package_flags[uri] = std::move(values);
                for (auto& [uri, text] : changes) {
                    auto& input = inputs[uri];
                    if (!defines_changed && input.saved && text && *input.saved == *text) continue;
                    if (!input.editor || bool(input.saved) != bool(text)) changed = true;
                    input.saved = text ? std::make_shared<const std::string>(*text) : nullptr;
                    if (!input.editor && input.saved) index_input(uri, input);
                    if (!input.saved && !input.editor) conditions.erase(uri);
                }
                std::erase_if(inputs, [](const auto& entry) {
                    return !entry.second.editor && !entry.second.saved;
                });
                std::erase_if(conditions, [&](const auto& entry) { return !inputs.contains(entry.first); });
                if (defines_changed) {
                    for (auto& [uri, input] : inputs)
                        if (input.editor && input.original()->contains('#')) index_input(uri, input);
                }
                return changed || defines_changed;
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
