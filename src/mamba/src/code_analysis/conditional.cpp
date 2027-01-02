#include <code_analysis/conditional.h>
#include <code_analysis/lexer/lexer.h>
#include <code_analysis/standard_library.h>
#include <messages.h>
#include <project_target.h>

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace mamba {
    static definitions platform_conditions(std::string_view machine, bool provider, bool release) {
        const bool managed = machine == "jvm" || machine == "msil" || machine == "wasm";
        const bool shader = machine == "vulkan";
        const auto native = managed || shader ? project_target{} : native_project_target(machine == "aarch64_bootstrap" ? "aarch64_darwin" : machine);
        const bool hosted = !managed && !shader && !provider && native.os != "uefi";
        const bool mobile = hosted && (native.os == "ios" || native.os == "android");
        return {
            {"target.windows", hosted && native.os == "windows"}, {"target.linux", hosted && native.os == "linux"},
            {"target.darwin", hosted && native.os == "darwin"}, {"target.posix", hosted && native.os != "windows"},
            {"target.android", hosted && native.os == "android"}, {"target.ios", hosted && native.os == "ios"},
            {"target.desktop", hosted && !mobile}, {"target.mobile", mobile},
            {"target.uefi", !provider && native.os == "uefi"},
            {"target.aarch64", native.arch == "aarch64"}, {"target.x86_64", native.arch == "x86_64"},
            {"target.jvm", machine == "jvm"}, {"target.msil", machine == "msil"}, {"target.wasm", machine == "wasm"}, {"target.vulkan", shader},
            {"target.hosted", hosted}, {"target.provider", provider}, {"target.freestanding", provider || native.os == "uefi"},
            {"target.debug", !release}, {"target.release", release}, {"target.allocation_failure", std::string("terminate")}
        };
    }

    definitions target_conditions(std::string_view machine, bool release) {
        const bool provider = machine != "jvm" && machine != "msil" && source_target_for(machine) == source_target::provider;
        return platform_conditions(machine, provider, release);
    }

    definitions library_conditions(source_target target, bool propagate_allocation_failure) {
        // source_target already accounts for the stream provider and managed backends.
        // Do not remap it through the build host when indexing another platform.
        static constexpr std::string_view machines[] = {
            "aarch64_linux", "x86_64_linux", "aarch64_darwin", "x86_64_darwin",
            "aarch64_android", "x86_64_android", "aarch64_ios", "x86_64_uefi",
            "x86_64_windows", "provider", "vulkan", "wasm", "aarch64_windows"
        };
        static_assert(std::size(machines) == source_target_count);
        auto flags = platform_conditions(machines[static_cast<unsigned>(target)], target == source_target::provider, false);
        if (propagate_allocation_failure) flags["target.allocation_failure"] = std::string("propagate");
        return flags;
    }

    bool condition_name(std::string_view name) {
        if (name.empty() || name == "target" || name == "defined") return false;
        const auto tokens = lex({0, name});
        return std::visit([&](const auto& columns) {
            return columns.kinds.size() == 1 && columns.kinds[0] == token_kind::identifier && columns.lengths[0] == name.size();
        }, tokens);
    }

    namespace {
        using enum token_kind;

        int precedence(token_kind kind) {
            switch (kind) {
                case double_pipe: return 1;
                case double_ampersand: return 2;
                case double_equals: case bang_equals: return 3;
                case less: case less_equals: case greater: case greater_equals: return 4;
                default: return 0;
            }
        }

        // Only directive expressions use this small, side-effect-free grammar.
        // Reuse Jvav's lexer for literal spelling, escapes, comments and operators.
        class expression {
            std::string_view source;
            const definitions& values;
            const language_pack& language;
            std::vector<token> tokens;
            std::size_t cursor = 0;

            [[noreturn]] void invalid() const { throw std::invalid_argument(language(msg::condition_invalid)); }

            bool accept(token_kind kind) {
                if (tokens[cursor].kind != kind) return false;
                ++cursor;
                return true;
            }

            bool boolean(const condition_value& value) const {
                if (const auto* flag = std::get_if<bool>(&value)) return *flag;
                throw std::invalid_argument(language(msg::condition_bool));
            }

            condition_value operand(bool evaluate, unsigned depth) {
                if (depth > 128) invalid();
                if (accept(open_parenthesis)) {
                    auto value = parse(1, evaluate, depth + 1);
                    if (!accept(close_parenthesis)) invalid();
                    return value;
                }
                if (accept(bang)) {
                    const auto value = operand(evaluate, depth + 1);
                    return evaluate && !boolean(value);
                }
                if (accept(true_keyword)) return true;
                if (accept(false_keyword)) return false;
                const bool negative = accept(minus);
                const auto& item = tokens[cursor];
                if (accept(number)) {
                    constexpr auto limit = std::uint64_t{1} << 63;
                    if (negative && item.integer_value == limit) return std::numeric_limits<std::int64_t>::min();
                    if (item.integer_value >= limit) invalid();
                    const auto value = static_cast<std::int64_t>(item.integer_value);
                    return negative ? -value : value;
                }
                if (negative) invalid();
                if (accept(string_literal)) {
                    std::string scratch;
                    if (const auto value = item.try_string_value(source, scratch)) return std::string(*value);
                    invalid();
                }
                if (!accept(identifier)) invalid();
                auto name = item.text(source);
                if (name == "defined") {
                    if (!accept(open_parenthesis) || !accept(identifier)) invalid();
                    name = tokens[cursor - 1].text(source);
                    if (!accept(close_parenthesis)) invalid();
                    return values.contains(name);
                }
                std::string attribute;
                if (name == "target" && accept(dot)) {
                    if (!accept(identifier)) invalid();
                    attribute = "target.";
                    attribute += tokens[cursor - 1].text(source);
                    name = attribute;
                }
                if (!evaluate) return false;
                const auto found = values.find(name);
                if (found == values.end()) throw std::invalid_argument(language(msg::condition_unknown, name));
                return found->second;
            }

            condition_value parse(int minimum, bool evaluate, unsigned depth) {
                auto left = operand(evaluate, depth);
                while (precedence(tokens[cursor].kind) >= minimum) {
                    const auto op = tokens[cursor++].kind;
                    const bool logical = op == double_ampersand || op == double_pipe;
                    const bool skip = evaluate && logical && boolean(left) == (op == double_pipe);
                    auto right = parse(precedence(op) + 1, evaluate && !skip, depth);
                    if (!evaluate || skip) continue;
                    if (logical) {
                        left = boolean(right);
                        continue;
                    }
                    if (left.index() != right.index() || (std::holds_alternative<bool>(left) && precedence(op) == 4))
                        throw std::invalid_argument(language(msg::condition_type));
                    switch (op) {
                        case double_equals: left = left == right; break;
                        case bang_equals: left = left != right; break;
                        case less: left = left < right; break;
                        case less_equals: left = left <= right; break;
                        case greater: left = left > right; break;
                        case greater_equals: left = left >= right; break;
                        default: invalid();
                    }
                }
                return left;
            }

        public:
            expression(std::string_view text, const definitions& values, const language_pack& language) : source(text), values(values), language(language) {
                std::visit([&](const auto& columns) {
                    if (!columns.diagnostics.empty()) invalid();
                    std::size_t integer = 0;
                    for (std::size_t i = 0; i < columns.kinds.size(); ++i) {
                        token item{columns.kinds[i], columns.starts[i], columns.lengths[i]};
                        if (item.kind == number) item.integer_value = columns.integer_values[integer++];
                        if (item.kind == escaped_string) {
                            item.kind = string_literal;
                            item.has_escapes = true;
                        }
                        tokens.push_back(item);
                    }
                }, lex({0, text}));
                tokens.push_back({end_of_file, text.size(), 0});
            }

            bool empty() const { return tokens[cursor].kind == end_of_file; }
            void require_end() const { if (!empty()) invalid(); }

            std::string name() {
                if (!accept(identifier)) throw std::invalid_argument(language(msg::condition_name));
                auto value = tokens[cursor - 1].text(source);
                if (value == "target" || value == "defined") throw std::invalid_argument(language(msg::condition_name));
                return std::string(value);
            }

            condition_value value() {
                auto result = parse(1, true, 0);
                require_end();
                return result;
            }

            condition_value definition() {
                if (empty()) return true;
                accept(equals);
                return value();
            }

            std::string message() {
                auto message = value();
                if (!std::holds_alternative<std::string>(message)) invalid();
                return std::get<std::string>(std::move(message));
            }

            bool condition() { return boolean(value()); }
        };

        struct branch {
            std::size_t line, offset;
            bool parent_active, taken, seen_else;
        };

        std::string_view trim(std::string_view text) {
            const auto first = text.find_first_not_of(" \t\v\f");
            if (first == text.npos) return {};
            return text.substr(first, text.find_last_not_of(" \t\v\f") - first + 1);
        }
    }

    void define_option(definitions& values, std::string_view argument, const language_pack& language) {
        const auto split = argument.find('=');
        const auto name = argument.substr(0, split);
        if (!condition_name(name)) throw std::invalid_argument(language(msg::condition_argument, argument));
        condition_value value = true;
        if (split != argument.npos) value = expression(argument.substr(split + 1), values, language).value();
        if (!values.emplace(name, std::move(value)).second) throw std::invalid_argument(language(msg::condition_duplicate, name));
    }

    bool evaluate_condition(std::string_view text, const definitions& values, const language_pack& language) {
        return expression(text, values, language).condition();
    }

    conditional_source select_branches(std::string_view source, const definitions& initial, const language_pack& language) {
        conditional_source result;
        if (!source.contains('#')) return result;

        // A hash inside a block comment can occupy the first column. Only
        // consult comment spans here, never propagate diagnostics from skipped code.
        std::vector<comment_span> comments;
        if (source.contains("/*")) std::visit([&](auto&& columns) { comments = std::move(columns.comments); }, lex({0, source}));
        std::size_t comment = 0;
        definitions values = initial;
        std::vector<branch> stack;
        bool active = true;
        std::size_t line = 0;
        for (std::size_t start = source.starts_with("\xef\xbb\xbf") ? 3 : 0; start < source.size(); ++line) {
            auto end = source.find_first_of("\r\n", start);
            if (end == source.npos) end = source.size();
            const auto text = trim(source.substr(start, end - start));
            const auto offset = text.empty() ? start : static_cast<std::size_t>(text.data() - source.data());
            while (comment < comments.size() && comments[comment].offset + comments[comment].length <= offset) ++comment;
            const bool directive = text.starts_with('#') && (comment == comments.size() || comments[comment].offset > offset);
            if (directive || !active) {
                if (!result.masked) {
                    result.masked.emplace(source);
                    if (source.starts_with("\xef\xbb\xbf")) std::fill_n(result.masked->data(), 3, ' ');
                }
                std::fill_n(result.masked->data() + start, end - start, ' ');
            }
            if (!directive && !active) {
                if (result.inactive.empty() || result.inactive.back().end != line) result.inactive.push_back({line, line + 1});
                else result.inactive.back().end = line + 1;
            }
            if (directive) {
                result.directives.push_back(line);
                const auto body = trim(text.substr(1));
                const auto keyword = body.substr(0, body.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789"));
                const auto tail = trim(body.substr(keyword.size()));
                using kind = condition_issue::kind;
                auto report = [&](std::string message, kind reason, bool warning = false) {
                    result.issues.push_back({line, offset, text.size(), std::move(message), warning, reason});
                };
                try {
                    if (keyword == "if") {
                        stack.push_back({line, offset, active, false, false});
                        active = false;
                        if (stack.back().parent_active) active = evaluate_condition(tail, values, language);
                        stack.back().taken = active;
                    } else if (keyword == "elif" || keyword == "else") {
                        if (stack.empty() || stack.back().seen_else) {
                            report(language(msg::condition_nesting, keyword), kind::nesting);
                        } else {
                            auto& group = stack.back();
                            active = false;
                            group.seen_else = keyword == "else";
                            if (group.seen_else) expression(tail, values, language).require_end();
                            if (group.parent_active && !group.taken) {
                                active = group.seen_else || evaluate_condition(tail, values, language);
                                group.taken = active;
                            }
                        }
                    } else if (keyword == "endif") {
                        if (stack.empty()) report(language(msg::condition_nesting, keyword), kind::nesting);
                        else {
                            active = stack.back().parent_active;
                            stack.pop_back();
                            expression(tail, values, language).require_end();
                        }
                    } else if (active && (keyword == "define" || keyword == "undef")) {
                        expression input(tail, values, language);
                        auto name = input.name();
                        if (keyword == "define") {
                            if (!values.emplace(name, input.definition()).second) {
                                report(language(msg::condition_duplicate, name), kind::duplicate_definition);
                            } else result.changes.push_back({line, std::move(name), true});
                        } else {
                            input.require_end();
                            values.erase(name);
                            result.changes.push_back({line, std::move(name), false});
                        }
                    } else if (active && (keyword == "error" || keyword == "warning")) {
                        if (tail.empty()) report(language(msg::condition_message, keyword), kind::missing_message);
                        else if (tail.starts_with('"')) report(expression(tail, values, language).message(), kind::user_message, keyword == "warning");
                        else report(std::string(tail), kind::user_message, keyword == "warning");
                    } else if (active) report(language(msg::condition_directive, keyword), kind::directive);
                } catch (const std::invalid_argument& error) {
                    report(error.what(), kind::expression);
                }
            }
            start = end;
            if (start < source.size() && source[start] == '\r') ++start;
            if (start < source.size() && source[start] == '\n') ++start;
        }
        for (const auto& group : stack) result.issues.push_back({group.line, group.offset, 1, language(msg::condition_missing), false, condition_issue::kind::missing_end});
        return result;
    }
}
