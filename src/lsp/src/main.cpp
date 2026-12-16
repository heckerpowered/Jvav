#include "analysis.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <iostream>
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
            std::optional<analysis> snapshot;

            void request(const json::value& id, std::string_view name, const json::object& message) {
                json::value result;
                if (state == phase::starting && name == "initialize") {
                    language = diagnostic_language(message);
                    result = json::object{ { "capabilities", analysis::capabilities() } };
                    state = phase::running;
                } else if (state == phase::starting) {
                    return fail(id, -32002, "Server not initialized");
                } else if (state == phase::shutdown || name == "initialize") {
                    return fail(id, -32600, "Invalid request");
                } else if (name == "shutdown") {
                    state = phase::shutdown;
                } else if (name == "textDocument/hover" || name == "textDocument/definition" ||
                           name == "textDocument/references" || name == "textDocument/completion" ||
                           name == "textDocument/documentSymbol" || name == "textDocument/semanticTokens/full") {
                    if (snapshot) result = snapshot->request(name, message.at("params"));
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

                if (!snapshot) snapshot.emplace(language);
                try {
                    snapshot->update(inputs);
                } catch (...) {
                    snapshot.reset();
                    throw;
                }

                std::size_t index = 0;
                for (auto& [uri, input] : inputs) {
                    const auto current = index++;
                    if (!input.editor) continue;
                    auto& editor = *input.editor;
                    auto diagnostics = snapshot->diagnostics(current);
                    if (editor.published && *editor.published == diagnostics) continue;
                    publish(uri, diagnostics, editor.version);
                    editor.published = std::move(diagnostics);
                }
            }

            void update_editor(std::string_view name, const json::value& params) {
                const auto& item = params.at("textDocument");
                const auto uri = string_from(item.at("uri"));
                if (name == "textDocument/didClose") {
                    if (auto it = inputs.find(uri); it != inputs.end()) {
                        it->second.editor.reset();
                        if (!it->second.saved) inputs.erase(it);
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
                inputs[uri].editor = buffer{ std::make_shared<const std::string>(std::move(text)), version, std::nullopt };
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
                    for (auto& [uri, input] : inputs) input.saved.reset();
                }
                for (auto& [uri, text] : changes) inputs[uri].saved = std::move(text);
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
