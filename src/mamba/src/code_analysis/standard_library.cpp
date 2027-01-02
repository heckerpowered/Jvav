#include <native_abi.h>
#include <code_analysis/standard_library.h>
#include <library_roles.h>

#include <code_analysis/binding/namespaces.h>
#include <code_analysis/conditional.h>
#include <code_analysis/lexer/lexer.h>

#include <algorithm>
#include <array>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <utility>

namespace mamba {
    source_target native_source_target() {
        return source_target::MAMBA_STREAM_TARGET;
    }

    source_target source_target_for(std::string_view machine) {
        if (machine == "wasm") return source_target::wasm;
        if (machine == "vulkan") return source_target::vulkan;
        if (machine == "jvm" || machine == "msil") return native_source_target();
        // Select sources before binding so that syscall numbers and handle
        // declarations belong to the target even during cross-compilation.
        if (machine.empty() || native_source_target() == source_target::provider) return native_source_target();
        if (machine == "aarch64_ios") return source_target::ios;
        if (machine == "aarch64_android") return source_target::android_arm64;
        if (machine == "x86_64_android") return source_target::android_x86_64;
        if (machine == "x86_64_uefi" || machine == "aarch64_uefi") return source_target::uefi;
        if (machine == "aarch64_darwin" || machine == "aarch64_bootstrap") return source_target::darwin_arm64;
        if (machine == "aarch64_linux") return source_target::linux_arm64;
        if (machine == "x86_64_darwin") return source_target::darwin_x86_64;
        if (machine == "x86_64_linux") return source_target::linux_x86_64;
        if (machine == "aarch64_windows") return source_target::windows_arm64;
        if (machine == "x86_64_windows") return source_target::windows;
        if (machine == "aarch64" || machine == "x86_64") {
            const auto host = native_source_target();
            if (is_windows_target(host)) return machine == "aarch64" ? source_target::windows_arm64 : source_target::windows;
            if (host == source_target::darwin_arm64 || host == source_target::darwin_x86_64)
                return machine == "aarch64" ? source_target::darwin_arm64 : source_target::darwin_x86_64;
            return machine == "aarch64" ? source_target::linux_arm64 : source_target::linux_x86_64;
        }
        return source_target::provider;
    }

    namespace {
        using enum source_target;
        constexpr std::pair<std::string_view, source_target> targets[] = {
            { "linux_arm64", linux_arm64 }, { "linux_x86_64", linux_x86_64 },
            { "darwin_arm64", darwin_arm64 }, { "darwin_x86_64", darwin_x86_64 },
            { "android_arm64", android_arm64 }, { "android_x86_64", android_x86_64 },
            { "ios", ios }, { "uefi", uefi }, { "windows", windows }, { "provider", provider }, { "vulkan", vulkan }, { "wasm", wasm },
            { "windows_arm64", windows_arm64 }
        };

        std::string_view selector(std::string_view source) {
            constexpr std::string_view prefix = "// jvav:target ";
            if (source.starts_with("\xef\xbb\xbf")) source.remove_prefix(3);
            if (!source.starts_with(prefix)) return {};
            source.remove_prefix(prefix.size());
            return source.substr(0, source.find_first_of(" \t\r\n"));
        }
    }

    bool source_enabled(std::string_view source, source_target target) {
        const auto label = selector(source);
        if (label.empty() || label == "terminate") return true;
        if (label == "propagate") return false;
        if (label == "non_wasm") return target != wasm;
        const bool android = target == android_arm64 || target == android_x86_64;
        const bool mobile = target == ios || android;
        const bool hosted = target != provider && target != vulkan && target != uefi && target != wasm;
        if (label == "arm64") return target == linux_arm64 || target == darwin_arm64 || target == android_arm64 || target == ios || target == windows_arm64;
        if (label == "windows") return is_windows_target(target);
        if (label == "hosted") return hosted;
        if (label == "desktop") return hosted && !mobile;
        if (label == "network_values") return (hosted && !mobile) || target == provider || target == uefi || target == wasm;
        if (label == "mobile") return mobile;
        if (label == "android") return android;
        if (label == "freestanding") return target == provider || target == uefi;
        if (label == "desktop_non_linux") return is_windows_target(target) || target == darwin_x86_64 || target == darwin_arm64;
        if (label == "desktop_posix") return hosted && !mobile && !is_windows_target(target);
        if (label == "linux") return target == linux_x86_64 || target == linux_arm64;
        if (label == "darwin") return target == darwin_x86_64 || target == darwin_arm64;
        if (label == "posix") return hosted && !is_windows_target(target);
        for (auto [name, candidate] : targets) if (label == name) return target == candidate;
        // Never hide a source on account of an unrecognized comment.
        return true;
    }

    source_target editing_target(std::string_view text) {
        if (source_enabled(text, native_source_target())) return native_source_target();
        for (auto [name, target] : targets) if (source_enabled(text, target)) return target;
        return native_source_target();
    }

    std::span<const library_source> all_library_sources() {
        // Use literal lengths so constant evaluation need not scan the entire library.
        using namespace std::string_view_literals;
        static constexpr library_source library[] = {
#include <stdlib.inc>
        };
        return library;
    }

    // Bundling strips only the outer file condition. Select the remaining
    // branches before scanning imports, and keep the masked bytes alive for
    // syntax trees and diagnostics that outlive the module selection.
    static std::span<const library_source> selected_library(source_target target, bool propagate) {
        struct selection {
            std::once_flag ready;
            std::deque<std::string> masked;
            std::vector<library_source> files;
        };
        static selection cache[source_target_count][2];
        auto& selected = cache[static_cast<unsigned>(target)][propagate];
        std::call_once(selected.ready, [&] {
            const auto flags = library_conditions(target, propagate);
            const language_pack language;
            for (auto file : all_library_sources()) {
                if (!library_source_enabled(file, target, propagate)) continue;
                if (file.text.contains('#')) {
                    auto branches = select_branches(file.text, flags, language);
                    for (const auto& issue : branches.issues)
                        if (!issue.warning) throw std::runtime_error(std::string(file.path) + ": " + issue.message);
                    if (branches.masked) file.text = selected.masked.emplace_back(std::move(*branches.masked));
                }
                selected.files.push_back(file);
            }
        });
        return selected.files;
    }

    std::span<const library_source> standard_library() {
        return selected_library(native_source_target(), false);
    }

    namespace {
        bool declares_machine(std::string_view source, std::string_view machine) {
            if (!source.contains("architecture") || !source.contains(machine)) return false;
            return std::visit([&](const auto& tokens) {
                auto text = [&](std::size_t i) { return source.substr(tokens.starts[i], tokens.lengths[i]); };
                std::size_t depth = 0;
                for (std::size_t i = 0; i + 2 < tokens.kinds.size(); ++i) {
                    using enum token_kind;
                    const auto kind = tokens.kinds[i];
                    if (kind == open_brace) ++depth;
                    if (kind == close_brace && depth) --depth;
                    if (depth || kind != identifier || tokens.kinds[i + 1] != identifier) continue;
                    const auto next = tokens.kinds[i + 2];
                    if ((next == colon || next == open_brace) && text(i) == "architecture" && text(i + 1) == machine) return true;
                }
                return false;
            }, lex({ 0, source }));
        }

        // Select the module of ::std.path.name without importing its short names.
        // Token boundaries exclude strings, comments and unrelated colons.
        void root_dependencies(std::string_view source, std::vector<std::string>& pending) {
            if (!source.contains("::") && !source.contains("bitfloat") && (!source.contains("default") || !source.contains(library_roles::default_hash))) return;
            std::visit([&](const auto& tokens) {
                using enum token_kind;
                const auto& kinds = tokens.kinds;
                for (std::size_t i = 0; i + 1 < kinds.size(); ++i) {
                    if (kinds[i] == identifier && kinds[i + 1] == open_parenthesis &&
                        source.substr(tokens.starts[i], tokens.lengths[i]) == "bitfloat") {
                        pending.emplace_back(library_roles::binary_float);
                        continue;
                    }
                    // Defaulted hash methods can have an explicit return type and contracts.
                    // Stop at the body so comments, strings and unrelated declarations do not count.
                    if (i && kinds[i - 1] == function_keyword && kinds[i] == identifier && source.substr(tokens.starts[i], tokens.lengths[i]) == library_roles::default_hash &&
                        kinds[i + 1] == open_parenthesis && i + 2 < kinds.size() && kinds[i + 2] == close_parenthesis) {
                        for (auto j = i + 3; j + 1 < kinds.size(); ++j) {
                            if (kinds[j] == open_brace || kinds[j] == close_brace || kinds[j] == semicolon || kinds[j] == function_keyword) break;
                            if (kinds[j] != equals) continue;
                            if (kinds[j + 1] == identifier && source.substr(tokens.starts[j + 1], tokens.lengths[j + 1]) == "default" &&
                                (j + 2 == kinds.size() || kinds[j + 2] != open_parenthesis)) pending.emplace_back(library_roles::hash_fields);
                            break;
                        }
                    }
                    if (i + 4 >= kinds.size()) continue;
                    if (kinds[i] != colon || kinds[i + 1] != colon || tokens.starts[i] + 1 != tokens.starts[i + 1] ||
                        kinds[i + 2] != identifier || source.substr(tokens.starts[i + 2], tokens.lengths[i + 2]) != "std") continue;
                    auto last = i + 2;
                    while (last + 2 < kinds.size() && kinds[last + 1] == dot && kinds[last + 2] == identifier) last += 2;
                    if (last == i + 2) continue;
                    const auto start = tokens.starts[i + 2];
                    pending.push_back(path_name(source.substr(start, tokens.starts[last - 2] + tokens.lengths[last - 2] - start)));
                }
            }, lex({ 0, source }));
        }

        // Leave diagnostics and name resolution to the normal front end.
        namespace_scope directives(std::string_view source) {
            using enum token_kind;
            namespace_scope scope;
            const auto tokens = lex_directives(source);
            const auto& kinds = tokens.kinds;
            for (std::size_t i = 0; i < kinds.size();) {
                const auto keyword = kinds[i++];
                if (keyword == semicolon) continue;
                if (keyword == open_bracket && i < kinds.size() && kinds[i] == identifier &&
                    source.substr(tokens.starts[i], tokens.lengths[i]) == "primitive") {
                    ++i;
                    if (i + 1 < kinds.size() && kinds[i] == open_parenthesis && kinds[i + 1] == close_parenthesis) i += 2;
                    if (i >= kinds.size() || kinds[i++] != close_bracket) break;
                    continue;
                }
                // Both standalone and trailing link requests can precede more imports.
                if (keyword == identifier && i < kinds.size() && kinds[i] == string_literal &&
                    source.substr(tokens.starts[i - 1], tokens.lengths[i - 1]) == "link") {
                    ++i;
                    continue;
                }
                if (keyword != namespace_keyword && keyword != import_keyword) break;
                if (i == kinds.size() || kinds[i] != identifier) break;
                const auto start = tokens.starts[i];
                while (i + 2 < kinds.size() && kinds[i + 1] == dot && kinds[i + 2] == identifier) i += 2;
                const auto end = tokens.starts[i] + tokens.lengths[i];
                auto name = path_name(source.substr(start, end - start));
                if (keyword == namespace_keyword) scope.name = std::move(name);
                else {
                    if ((name == "C" || name == "cpp") && i + 1 < kinds.size() && kinds[i + 1] == string_literal) ++i;
                    scope.imports.push_back(std::move(name));
                }
                ++i;
            }
            return scope;
        }
    } // namespace

    namespace_scope source_scope(std::string_view source) {
        return directives(source);
    }

    std::string source_namespace(std::string_view source) {
        return directives(source).name;
    }

    std::string library_source::original_text() const {
        constexpr std::string_view prefix = "#if ", suffix = "#endif\n";
        std::string result(text);
        if (!condition.empty()) {
            result.replace(0, prefix.size(), prefix);
            result.replace(prefix.size(), condition.size(), condition);
            result.replace(result.size() - suffix.size(), suffix.size(), suffix);
        }
        return result;
    }

    bool library_source_enabled(const library_source& file, source_target target, bool propagate_allocation_failure) {
        if (file.condition.empty()) return source_enabled(file.text, target);
        // Generated headers share a handful of expressions. Evaluate each
        // once per configuration, including when building a cross-target index.
        static const auto selections = [] {
            std::map<std::string_view, std::array<unsigned, 2>> masks;
            for (const auto& source : all_library_sources())
                if (!source.condition.empty()) masks.try_emplace(source.condition);
            const language_pack language;
            for (unsigned i = 0; i < source_target_count; ++i) {
                for (bool propagate : {false, true}) {
                    const auto flags = library_conditions(static_cast<source_target>(i), propagate);
                    for (auto& [condition, bits] : masks)
                        if (evaluate_condition(condition, flags, language)) bits[propagate] |= 1u << i;
                }
            }
            return masks;
        }();
        const auto found = selections.find(file.condition);
        if (found == selections.end()) return evaluate_condition(file.condition, library_conditions(target, propagate_allocation_failure), language_pack{});
        return (found->second[propagate_allocation_failure] & (1u << static_cast<unsigned>(target))) != 0;
    }

    std::vector<library_source> standard_library_for(std::span<const std::string_view> sources, std::string_view machine) {
        return standard_library_for(sources, machine, source_target_for(machine));
    }

    std::vector<library_source> standard_library_for(std::span<const std::string_view> sources, std::string_view machine, source_target target, bool propagate_allocation_failure) {
        std::set<std::string> provided;
        std::vector<std::string> pending;
        for (const auto source : sources) {
            auto scope = directives(source);
            root_dependencies(source, pending);
            if (!scope.name.empty()) provided.insert(std::move(scope.name));
            std::ranges::move(scope.imports, std::back_inserter(pending));
            if (!machine.empty() && declares_machine(source, machine)) machine = {};
        }
        const auto library = selected_library(target, propagate_allocation_failure);
        if (!machine.empty()) {
            for (const auto& file : library) {
                if (declares_machine(file.text, machine)) pending.push_back(source_namespace(file.text));
            }
        }
        if (propagate_allocation_failure) pending.emplace_back(library_roles::allocator);
        if (pending.empty()) return {};
        std::set<std::string_view> conditional, enabled;
        for (const auto& [path, trigger] : library_roles::direct_imports) {
            conditional.insert(path);
            if (!provided.contains(native_abi::scope) && std::ranges::contains(pending, trigger)) enabled.insert(path);
        }

        std::multimap<std::string, library_source> modules;
        for (const auto& file : library) modules.emplace(source_namespace(file.text), file);
        std::vector<library_source> result;
        std::vector<library_source> extensions;
        while (!pending.empty()) {
            const auto [name, first] = provided.insert(std::move(pending.back()));
            pending.pop_back();
            if (!first) continue;
            const auto [begin, end] = modules.equal_range(*name);
            for (auto it = begin; it != end; ++it) {
                const auto& file = it->second;
                if (conditional.contains(file.path) && !enabled.contains(file.path)) continue;
                // A specialization shared by two modules must not pull in
                // the other module's native dependencies on its own.
                if (std::string_view(file.path).ends_with(".extension.jvav")) {
                    extensions.push_back(file);
                    continue;
                }
                result.push_back(file);
                root_dependencies(file.text, pending);
                std::ranges::move(directives(file.text).imports, std::back_inserter(pending));
            }
        }
        for (const auto& file : extensions) {
            const auto imports = directives(file.text).imports;
            if (std::ranges::all_of(imports, [&](const auto& name) { return provided.contains(name); }))
                result.push_back(file);
        }
        return result;
    }
} // namespace mamba
