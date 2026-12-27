#include <header_index.h>
#include <code_analysis/lexer/lexer.h>
#include <cpp_adapter.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <fstream>
#include <map>
#include <optional>
#include <tuple>

namespace jvav {
    namespace fs = std::filesystem;

    namespace {
        struct standard_header {
            std::string_view name;
            bool cpp;
            std::string_view symbols;
        };
        constexpr standard_header standard_headers[] = {
#include "standard_headers.inc"
        };

        bool source_file(const fs::path& path) {
            const auto suffix = path.extension().string();
            return suffix.empty() || suffix == ".h" || suffix == ".hpp" || suffix == ".hh" || suffix == ".hxx" ||
                   suffix == ".inc" || suffix == ".inl" || suffix == ".def" || suffix == ".c" ||
                   suffix == ".cc" || suffix == ".cpp" || suffix == ".cxx" || suffix == ".C";
        }

        bool identifier(std::string_view name) {
            return !name.empty() && !name.starts_with("__") && !(name.front() >= '0' && name.front() <= '9') &&
                   name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == name.npos;
        }

        int standard_kind(std::string_view name, std::string_view header, bool cpp) {
            if (name == "FILE" || name == "ostream" || name.ends_with("_t")) return 7;
            if (!cpp) return name.front() >= 'A' && name.front() <= 'Z' ? 21 : 3;
            if (header == "iostream" && name != "endl") return 21;
            if (name == header || name == "pair" || name == "unique_ptr" || name == "shared_ptr" ||
                name == "weak_ptr" || name == "function" || name == "multiset" || name == "multimap" ||
                name == "priority_queue" || name == "unordered_multiset" || name == "unordered_multimap") return 7;
            return 3;
        }

        using parameter = header_index::parameter;
        using type = mamba::type_symbol;

        // The standard-library name index also contains macros, values and
        // classes. Only add receiver shapes for callable families supported
        // by the bridge. These are hints, never permission to make a call.
        std::optional<parameter> standard_parameter(std::string_view header, std::string_view name, bool cpp) {
            using enum parameter::kind;
            auto one_of = [name](std::string_view words) {
                while (!words.empty()) {
                    const auto word = words.substr(0, words.find(' '));
                    if (word == name) return true;
                    words.remove_prefix(std::min(words.size(), word.size() + 1));
                }
                return false;
            };
            if (header == "algorithm" && one_of("min max clamp")) return parameter{algorithm};
            if (header == "numeric") {
                if (name == "gcd") return parameter{integral};
                if (name == "lcm") return parameter{integral, type::error, true};
                if (name == "midpoint") return parameter{arithmetic, type::error, true};
            }
            if (header == "bit") {
                if (name == "byteswap") return parameter{integral, type::error, true};
                if (one_of("bit_ceil bit_floor bit_width countl_one countl_zero countr_one countr_zero has_single_bit popcount rotl rotr"))
                    return parameter{unsigned_integer, type::error, true};
            }
            if (header == "utility" && one_of("cmp_equal cmp_not_equal cmp_greater cmp_greater_equal cmp_less cmp_less_equal"))
                return parameter{integral, type::error, true};
            if (header == "string") {
                if (name == "to_string") return parameter{arithmetic, type::error, true};
                if (one_of("stod stoi stol stoll stoul stoull")) return parameter{concrete, type::string, true};
            }
            if (header == "cmath" || header == "math.h") {
                if (one_of("acos acosh asin asinh atan atan2 atanh cbrt ceil copysign cos cosh erf erfc exp exp2 expm1 fabs fdim floor fma fmax fmin fmod hypot ilogb ldexp lgamma llrint llround log log10 log1p log2 logb lrint lround nearbyint nextafter pow remainder rint round scalbn scalbln sin sinh sqrt tan tanh tgamma trunc"))
                    return cpp ? parameter{arithmetic, type::error, true} : parameter{concrete, type::real};
                if (cpp && one_of("abs fpclassify isfinite isinf isnan isnormal signbit")) return parameter{arithmetic, type::error, true};
                if (!cpp && one_of("frexp modf remquo")) return parameter{concrete, type::real, true};
            }
            // Darwin's C character classifiers are inline definitions, which
            // the C importer deliberately skips.
            if (header == "cctype") return parameter{arithmetic, type::error, true};
#ifndef __APPLE__
            if (header == "ctype.h") return parameter{concrete, type::integer};
#endif
            if (header == "cstdio" && name == "putchar") return parameter{arithmetic, type::error, true};
            if (header == "cstdlib" && one_of("abs labs llabs srand")) return parameter{arithmetic, type::error, true};
            constexpr auto characters = mamba::pointer_to(type::char8, 1);
            if (header == "stdio.h") {
                if (name == "putchar") return parameter{concrete, type::integer};
                if (one_of("fputc putc ungetc")) return parameter{concrete, type::integer, true};
                if (one_of("puts printf")) return parameter{concrete, characters};
                if (one_of("fopen freopen perror remove rename scanf sscanf")) return parameter{concrete, characters, true};
            }
            if (header == "stdlib.h") {
                if (one_of("abs div exit quick_exit")) return parameter{concrete, type::integer};
                if (one_of("labs ldiv")) return parameter{concrete, mamba::lookup_type(mamba::cpp::scalar("long"))};
                if (one_of("llabs lldiv")) return parameter{concrete, mamba::integer_type(64)};
                if (name == "srand") return parameter{concrete, mamba::integer_type(32, true)};
                if (one_of("atof atoi atol atoll strtod strtol strtoll strtoul strtoull getenv system")) return parameter{concrete, characters, true};
                if (one_of("malloc calloc aligned_alloc")) return parameter{concrete, mamba::usize_type, true};
                if (one_of("free realloc qsort")) return parameter{concrete, mamba::pointer_to(type::void_type), true};
            }
            if (header == "string.h") {
                if (one_of("strlen strcmp")) return parameter{concrete, characters};
                if (one_of("strchr strcoll strcspn strncmp strpbrk strrchr strspn strstr")) return parameter{concrete, characters, true};
                if (one_of("strcat strcpy strncat strncpy strtok strxfrm")) return parameter{concrete, mamba::pointer_to(type::char8), true};
                if (one_of("memchr memcmp")) return parameter{concrete, mamba::pointer_to(type::void_type, 1), true};
                if (one_of("memcpy memmove memset")) return parameter{concrete, mamba::pointer_to(type::void_type), true};
                if (name == "strerror") return parameter{concrete, type::integer, true};
            }
            if (header == "signal.h" && name == "raise") return parameter{concrete, type::integer};
            if (header == "inttypes.h" && name == "imaxabs") return parameter{concrete, mamba::integer_type(64)};
            if (header == "fenv.h" && one_of("feclearexcept feraiseexcept fesetround fetestexcept")) return parameter{concrete, type::integer};
            return {};
        }

        using tokens = std::span<const std::string_view>;

        // Normalize common C spellings once per declaration. An unrecognized
        // name may come from a typedef in another file, so it is not proof
        // that a particular scalar cannot be passed.
        type scalar_type(tokens words) {
            std::string spelling;
            for (const auto word : words) {
                if (word == "const" || word == "volatile" || word == "restrict" || word == "&" || word == "&&") continue;
                if (word == ":" || word == "::") {
                    spelling += word;
                    continue;
                }
                if (!identifier(word)) break;
                if (!spelling.empty() && !spelling.ends_with(':')) {
                    if (word != "char" && word != "long" && word != "short" && word != "int" && word != "double") break;
                    spelling += ' ';
                }
                spelling += word;
            }
            if (spelling == "_Bool") return type::boolean;
            if (spelling == "signed") return type::integer;
            if (spelling == "unsigned") return mamba::integer_type(32, true);
            if (spelling.ends_with(" int") && spelling != "unsigned int" && spelling != "signed int") spelling.resize(spelling.size() - 4);
            if (spelling.starts_with("signed ") && spelling != "signed char") spelling.erase(0, 7);
            return mamba::lookup_type(mamba::cpp::scalar(spelling));
        }

        std::optional<parameter> first_parameter(tokens result, tokens arguments, bool cpp) {
            using enum parameter::kind;
            if (arguments.empty() || arguments.front() == "." || arguments.front() == "...") return {};
            std::size_t end = 0;
            for (std::size_t nesting = 0; end < arguments.size(); ++end) {
                const auto word = arguments[end];
                if (!nesting && (word == "," || word == "=")) break;
                if (word == "(" || word == "<") ++nesting;
                if ((word == ")" || word == ">") && nesting) --nesting;
            }
            const auto first = arguments.first(end);
            if (first.empty()) return {};
            const auto has = [](tokens list, std::string_view word) { return std::ranges::contains(list, word); };
            if (!cpp && (has(result, "float") || has(arguments, "float"))) return {};
            const auto pointers = std::ranges::count(first, "*") + has(first, "[");
            if (cpp && pointers) return {}; // The C++ bridge cannot pass raw pointers.
            if (has(first, "(")) return cpp ? parameter{cpp_value, type::error, true} : parameter{callback, type::error, true};
            const bool unsafe = cpp || has(result, "*") || has(arguments, "*") || has(arguments, "[") || has(arguments, "...") || has(arguments, ".");
            auto value = scalar_type(first);
            if (value == type::void_type && !pointers) return {};
            if (value == type::error) {
                if (cpp) return parameter{cpp_value, type::error, true};
                if (pointers) return parameter{pointer, type::error, true};
                return parameter{has(first, "struct") ? record : alias, type::error, unsafe};
            }
            const auto star = std::ranges::find(first, "*");
            const bool read_only = has(first.first(star - first.begin()), "const");
            for (auto i = 0; i < pointers; ++i) value = mamba::pointer_to(value, !i && read_only);
            if (value == type::error) return {};
            return parameter{concrete, value, unsafe};
        }
    }

    header_index::header_index() {
        // No project or include directories. This immutable catalog is
        // available while a workspace is still being scanned.
        build();
    }

    header_index::header_index(std::span<const std::string> includes, std::string project, std::set<fs::path> directories, std::set<fs::path> nested)
        : includes(includes.begin(), includes.end()), project(std::move(project)), directories(std::move(directories)), nested(std::move(nested)) {
        initial_scan = std::async(std::launch::async | std::launch::deferred, [this] {
            try {
                build();
            } catch (...) {
                close_discovery();
                throw;
            }
        });
    }

    void header_index::invalidate(const fs::path& path) {
        std::lock_guard lock(access);
        if (source_file(path)) dirty = true;
    }

    bool header_index::pending() {
        std::lock_guard lock(access);
        return !dirty && initial_scan.valid() && initial_scan.wait_for(std::chrono::seconds(0)) == std::future_status::timeout;
    }

    bool header_index::supersedes_preview() {
        std::lock_guard lock(access);
        if (dirty) return true;
        if (initial_scan.valid() && initial_scan.wait_for(std::chrono::seconds(0)) == std::future_status::timeout) return false;
        // A pending lookup already included the standard catalog. Finishing
        // a scan with no project or configured headers changes no candidates.
        // build() appends the standard entries after all discovered files.
        return headers.empty() || headers.front().source != origin::standard;
    }

    std::size_t header_index::standard_prefix_count(char initial) {
        static constexpr auto counts = [] {
            std::array<std::size_t, 256> result{};
            for (const auto& header : standard_headers) {
                bool first = true;
                for (unsigned char c : header.symbols) {
                    if (first && c != ' ') ++result[c];
                    first = c == ' ';
                }
            }
            return result;
        }();
        return counts[static_cast<unsigned char>(initial)];
    }

    bool header_index::standard_cpp_import(std::string_view literal) const {
        if (literal.size() < 3 || literal.front() != '<' || literal.back() != '>') return false;
        const auto name = literal.substr(1, literal.size() - 2);
        if (!std::ranges::any_of(standard_headers, [&](const auto& header) { return header.cpp && header.name == name; })) return false;
        for (const auto& path : includes) {
            std::error_code error;
            if (fs::is_regular_file(fs::path(path) / name, error)) return false;
        }
        return true;
    }

    void header_index::index_standard(std::string_view name, std::string_view group, bool cpp, std::size_t file) {
        while (!group.empty()) {
            const auto word = group.substr(0, group.find(' '));
            group.remove_prefix(std::min(group.size(), word.size() + 1));
            if (!identifier(word)) continue;
            // Mamba's stream adapter provides these bindings together, and
            // only when iostream is present. Input and wide streams have no adapter.
            if (name == "iostream" && word != "cout" && word != "clog" && word != "cerr") continue;
            if (name == "ostream" && (word == "endl" || word == "ostream")) continue;
            symbols.push_back({std::string(word), {}, file, standard_kind(word, name, cpp), cpp});
            symbols.back().first = standard_parameter(name, word, cpp);
        }
        if (name == "iostream") {
            symbols.push_back({"endl", {}, file, 21, true});
            symbols.push_back({"ostream", {}, file, 7, true});
        }
    }

    void header_index::close_discovery() {
        {
            std::lock_guard lock(progress);
            closed = true;
        }
        published.notify_all();
    }

    void header_index::sort_symbols(std::vector<symbol>& entries) const {
        std::ranges::sort(entries, [&](const auto& a, const auto& b) {
            return std::tie(a.name, a.cpp, headers[a.file].name, a.file, a.owner, a.kind) <
                std::tie(b.name, b.cpp, headers[b.file].name, b.file, b.owner, b.kind);
        });
    }

    void header_index::build() {
        {
            std::lock_guard lock(progress);
            headers.clear();
            symbols.clear();
            receiver_groups.clear();
        }
        std::set<fs::path> visited;
        std::set<std::string> configured;
        auto scan = [&](const fs::path& root, origin source, bool recursive) {
            if (root.empty() || root == root.root_path()) return;
            std::error_code error;
            // Large vendored trees must not turn the first completion into a
            // full SDK crawl. Never follow directory symlinks out of the project.
            std::size_t bytes = 32 << 20;
            std::size_t entries = 16384;
            fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, error);
            for (; !error && it != fs::recursive_directory_iterator{} && entries && bytes; it.increment(error), --entries) {
                const auto& entry = *it;
                const auto path = entry.path().lexically_normal();
                const auto name = path.filename().string();
                std::error_code status;
                if (entry.is_directory(status)) {
                    if (!recursive || name.starts_with('.') || name == "node_modules" || name == "build" || name == "out" ||
                        name.starts_with("cmake-build-") || nested.contains(path) || it.depth() >= 16 ||
                        (source == origin::local && fs::is_regular_file(path / "build.jvav", status)))
                        it.disable_recursion_pending();
                    continue;
                }
                if (name.starts_with('.') || !source_file(path) || !entry.is_regular_file(status) || entry.is_symlink(status)) continue;
                const auto key = source == origin::include ? path.lexically_relative(root).generic_string() : path.generic_string();
                if (key.find_first_of("\"\\<>\r\n") != key.npos) continue;
                if (source == origin::include && !configured.insert(key).second) continue;
                if (!visited.insert(path).second) continue;
                const auto size = entry.file_size(status);
                if (status || !size || size > (2 << 20) || size > bytes) continue;
                bytes -= size;
                std::string text(size, '\0');
                if (!std::ifstream(path, std::ios::binary).read(text.data(), size) || text.contains('\0')) continue;
                {
                    std::lock_guard lock(progress);
                    headers.push_back({key, source, source == origin::include ? path : fs::path{}});
                    index_file(path, text, headers.size() - 1);
                }
                published.notify_all();
            }
        };
        for (const auto& path : includes) scan(fs::path(path).lexically_normal(), origin::include, true);
        for (const auto& directory : directories) scan(directory, origin::local, false);
        scan(project, origin::local, true);
        close_discovery();
        for (const auto& [name, cpp, group] : standard_headers) {
            if (configured.contains(std::string(name))) continue;
            headers.push_back({std::string(name), origin::standard});
            index_standard(name, group, cpp, headers.size() - 1);
        }
        sort_symbols(symbols);
        // A single import makes every overload available. Keep the name if
        // any one of its first parameters is a possible match.
        std::size_t count = 0;
        for (std::size_t i = 0; i < symbols.size(); ++i) {
            auto& entry = symbols[i];
            const bool overload = count && symbols[count - 1].same_export(entry);
            if (entry.first) {
                const auto index = overload ? count - 1 : count;
                auto& group = receiver_groups[{*entry.first, entry.cpp}];
                if (group.empty() || group.back() != index) group.push_back(index);
            }
            if (overload) continue;
            if (count != i) symbols[count] = std::move(entry);
            ++count;
        }
        symbols.resize(count);
    }

    void header_index::index_file(const fs::path& path, std::string_view text, std::size_t file) {
        // Only consider declarations at file or namespace scope. The ordinary
        // lexer skips comments and literals, including examples inside headers.
        std::vector<std::string_view> words;
        std::vector<std::string_view> constants;
        std::visit([&](const auto& tokens) {
            auto token = [&](std::size_t i) { return text.substr(tokens.starts[i], tokens.lengths[i]); };
            for (std::size_t i = 0; i < tokens.kinds.size(); ++i) {
                if (token(i) != "#") {
                    words.push_back(token(i));
                    continue;
                }
                auto end = text.find('\n', tokens.starts[i]);
                while (end != text.npos && end && text[end - 1] == '\\') end = text.find('\n', end + 1);
                const auto first = ++i;
                while (i < tokens.kinds.size() && tokens.starts[i] < end) ++i;
                if (i >= first + 3 && token(first) == "define" && identifier(token(first + 1))) {
                    auto value = first + 2;
                    while (value < i && (token(value) == "(" || token(value) == "-")) ++value;
                    if (value < i && token(value).find_first_of("0123456789") == 0) constants.push_back(token(first + 1));
                }
                --i;
            }
        }, mamba::lex({0, text}));
        const auto suffix = path.extension().string();
        const bool cpp = suffix != ".c" && ((suffix != ".h" && suffix != ".inc") ||
            std::ranges::contains(words, "namespace") || std::ranges::contains(words, "template") ||
            std::ranges::contains(words, "class") || std::ranges::contains(words, "constexpr"));
        std::string owner;
        auto add = [&](std::string_view name, int kind) {
            if (!identifier(name) || name == "main" || name == "operator" || name == "noexcept") return;
            symbols.push_back({std::string(name), owner, file, kind, cpp});
        };
        if (!cpp) for (const auto name : constants) add(name, 21);

        std::vector<std::size_t> namespaces;
        std::size_t start = 0;
        auto contains = [&](std::size_t end, std::string_view word) {
            return std::find(words.begin() + start, words.begin() + end, word) != words.begin() + end;
        };
        for (std::size_t i = 0; i < words.size(); ++i) {
            const auto word = words[i];
            if (word == "}") {
                if (!namespaces.empty()) {
                    owner.resize(namespaces.back());
                    namespaces.pop_back();
                }
                start = i + 1;
            } else if (word == ";") {
                if (i > start && contains(i, "typedef")) add(words[i - 1], 7);
                start = i + 1;
            } else if (word == "{") {
                if (i > start && (words[start] == "namespace" || (words[start] == "extern" && words[i - 1] == "\"C\""))) {
                    namespaces.push_back(owner.size());
                    if (words[start] == "namespace") {
                        for (auto j = start + 1; j < i; ++j) {
                            if (!identifier(words[j])) continue;
                            if (!owner.empty()) owner += '.';
                            owner += words[j];
                        }
                    }
                    start = i + 1;
                    continue;
                }
                const bool enumeration = !cpp && contains(i, "enum");
                const bool alias = contains(i, "typedef");
                // Skip bodies and members. Only C enumerators are exported
                // individually by the C importer.
                std::size_t depth = 1;
                while (i + 1 < words.size() && depth) {
                    const auto current = words[++i];
                    if (current == "{") ++depth;
                    else if (current == "}") --depth;
                    else if (enumeration && depth == 1 && (words[i - 1] == "{" || words[i - 1] == ",")) add(current, 21);
                }
                if (!alias) start = i + 1;
            } else if (word == "(") {
                const auto open = i;
                const bool function = i >= start + 2 && !contains(i, "=") && !contains(i, "typedef") &&
                    (cpp || (!contains(i, "static") && !contains(i, "inline") && i + 1 < words.size() && words[i + 1] != ")"));
                std::size_t depth = 1;
                while (i + 1 < words.size() && depth) {
                    const auto current = words[++i];
                    if (current == "(") ++depth;
                    else if (current == ")") --depth;
                }
                if (!function) continue;
                const auto count = symbols.size();
                add(words[open - 1], 3);
                if (depth || count == symbols.size()) continue;
                const tokens declaration(words);
                symbols.back().first = first_parameter(declaration.subspan(start, open - start - 1), declaration.subspan(open + 1, i - open - 1), cpp);
            } else if (i + 1 < words.size() && (word == "struct" || word == "class" || word == "using")) {
                if (word == "class" && i && words[i - 1] == "<") continue;
                if (word == "using" && (i + 2 >= words.size() || words[i + 2] != "=")) continue;
                add(words[i + 1], word == "struct" ? 22 : 7);
            }
        }
    }

    std::vector<header_index::match> header_index::find_discovered(const fs::path& directory, std::string_view prefix, bool types_only) {
        std::unique_lock lock(progress);
        std::size_t examined = 0;
        std::vector<symbol> matches;
        for (;;) {
            published.wait(lock, [&] { return closed || examined < symbols.size(); });
            if (closed) return {};
            // Use the same ordering and conflict checks as a full lookup.
            // A complete file includes every overload and namespace it exports.
            for (; examined < symbols.size(); ++examined) {
                const auto& entry = symbols[examined];
                if (entry.name.starts_with(prefix)) matches.push_back(entry);
            }
            if (matches.empty()) continue;
            sort_symbols(matches);
            // Namespace conflicts are checked on adjacent, distinct exports.
            // Collapse overloads just as the final receiver index does.
            matches.erase(std::ranges::unique(matches, &symbol::same_export).begin(), matches.end());
            auto found = lookup(matches, directory, {}, prefix, types_only, {});
            if (!found.empty()) return found;
            matches.clear();
        }
    }

    std::vector<header_index::match> header_index::find(const fs::path& directory, std::string_view qualifier, std::string_view prefix, bool types_only, const accepts_receiver& accepts, header_completion* completion) {
        if ((accepts || completion) && pending()) {
            static const header_index standard;
            auto builtins = standard.lookup(standard.symbols, directory, qualifier, prefix, types_only, accepts, includes);
            if (accepts) return builtins;
            if (completion->has_prefix || !builtins.empty()) {
                completion->incomplete = true;
                return builtins;
            }
            if (qualifier.empty() && !prefix.empty()) {
                auto early = find_discovered(directory, prefix, types_only);
                if (!early.empty()) {
                    completion->incomplete = true;
                    return early;
                }
            }
        }
        std::lock_guard lock(access);
        if (initial_scan.valid()) initial_scan.get();
        if (dirty) {
            build();
            dirty = false;
        }
        return lookup(symbols, directory, qualifier, prefix, types_only, accepts);
    }

    std::vector<header_index::match> header_index::lookup(std::span<const symbol> entries, const fs::path& directory, std::string_view qualifier, std::string_view prefix, bool types_only, const accepts_receiver& accepts, std::span<const std::string> pending_includes) const {
        std::vector<match> result;
        std::set<std::pair<std::string_view, std::size_t>> seen;
        std::map<std::size_t, std::string> directives;
        auto directive = [&](const symbol& symbol) -> std::string {
            const auto& [name, source, include_path] = headers[symbol.file];
            if (source == origin::local) {
                auto relative = fs::path(name).lexically_relative(directory).generic_string();
                if (relative.empty()) return {};
                if (!relative.starts_with("../")) relative = "./" + relative;
                return '"' + relative + '"';
            }
            std::error_code error;
            for (const auto& path : pending_includes) {
                if (fs::is_regular_file(fs::path(path) / name, error)) return {};
            }
            if (symbol.cpp && name.find_first_of(" \t") == name.npos) return '<' + name + '>';
            // A quoted include is looked up beside the Jvav source first.
            if (!directory.empty() && directory / name != include_path && fs::is_regular_file(directory / name, error)) return {};
            return '"' + name + '"';
        };
        auto append = [&](auto it, bool unsafe) {
            const auto& [name, owner, file, kind, cpp, first] = *it;
            if (types_only && kind != 7 && kind != 22) return;
            if (qualifier == "C" && cpp) return;
            if (!qualifier.empty() && qualifier != "C" && !cpp) return;
            if (qualifier.starts_with("cpp.") && qualifier.substr(4) != owner) return;
            // Importing this file would expose multiple C++ namespaces with
            // the same name. Keep only explicitly qualified suggestions.
            if (cpp && !qualifier.starts_with("cpp.")) {
                auto conflicts = [&](const symbol& other) { return other.file == file && other.name == name && other.owner != owner; };
                if ((it != entries.begin() && conflicts(*(it - 1))) || (it + 1 != entries.end() && conflicts(*(it + 1)))) return;
            }
            if (!accepts && qualifier.empty() && cpp && headers[file].source == origin::standard &&
                it != entries.begin() && (it - 1)->name == name && !(it - 1)->cpp && name != "clog") return;
            if (!seen.emplace(name, file).second) return;
            auto [entry, inserted] = directives.try_emplace(file);
            if (inserted) entry->second = directive(*it);
            if (entry->second.empty()) return;
            auto detail = cpp && headers[file].source == origin::standard ? "std::" + name :
                          owner.empty() ? name : owner + "." + name;
            result.push_back({name, entry->second, std::move(detail), kind, cpp, unsafe});
        };
        if (!accepts) {
            const auto first = std::ranges::lower_bound(entries, prefix, {}, &symbol::name);
            for (auto it = first; it != entries.end() && it->name.starts_with(prefix); ++it) append(it, false);
            return result;
        }

        // Match once per distinct first parameter. When several overloads
        // apply, sort the candidate without an unsafe requirement first.
        std::vector<std::pair<std::size_t, bool>> selected;
        for (const auto& [key, group] : receiver_groups) {
            const auto& [param, cpp] = key;
            if (!accepts(param, cpp)) continue;
            for (const auto index : group) {
                if (entries[index].name.starts_with(prefix)) selected.emplace_back(index, param.unsafe);
            }
        }
        std::ranges::sort(selected);
        for (const auto& [index, unsafe] : selected) append(entries.begin() + index, unsafe);
        return result;
    }
} // namespace jvav
