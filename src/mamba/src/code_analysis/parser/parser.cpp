#include <code_analysis/parser/parser.h>

#include <messages.h>

#include <code_analysis/parser/parse_members.h>
#include <code_analysis/parser/parse_task.h>

#include <deque>
#include <utility>

namespace mamba::detail {
    namespace {
        using enum token_kind;

        source_span span_of(const token& item) noexcept {
            return { item.offset, item.length };
        }

        bool starts_function(token_kind kind) {
            return kind == function_keyword || kind == pure_keyword || kind == inline_keyword || kind == forceinline_keyword;
        }

        bool has_lexical_error(token_kind kind) noexcept {
            return kind == bad_token || kind == invalid_integer || kind == unterminated_string;
        }

        // Higher levels bind more tightly. Assignment is the lowest valid level.
        enum precedence {
            not_an_operator,
            assignment,
            disjunction,
            conjunction,
            comparison,
            addition,
            multiplication,
            prefix
        };

        // Suspended rules keep tokens by value. They never borrow a chunk
        // between callbacks and require the parser itself to stay in place.
        class parser {
        public:
            parser(std::size_t file_index, std::string_view source, parse_result& output, const member_consumer& on_member) :
                file_index(file_index), source(source), output(output), on_member(on_member),
                root(parse_compilation_unit()), resume_at(root.initial_handle()) {}

            void consume(token_cursor& input) {
                if (!input.peek()) {
                    return; // A nonfinal chunk containing only whitespace.
                }
                cursor = &input;
                current = cursor->take();
                resume_at.resume();
                cursor = nullptr;

                if (root.done()) {
                    output.tree.root = root.result();
                }
            }

        private:
            std::size_t file_index;
            std::string_view source;
            parse_result& output;
            const member_consumer& on_member;
            parse_task root;
            std::coroutine_handle<> resume_at;
            token_cursor* cursor = nullptr;
            token current{};
            std::size_t previous_end = 0;

            // Return the consumed token once its successor is available. A
            // zero-width token was inserted for recovery and consumes nothing.
            struct token_read {
                parser& owner;
                token value;

                bool await_ready() const {
                    if (value.length == 0) {
                        return true;
                    }
                    owner.previous_end = value.offset + value.length;
                    if (!owner.cursor->peek()) {
                        return false;
                    }
                    owner.current = owner.cursor->take();
                    return true;
                }

                void await_suspend(std::coroutine_handle<> rule) const noexcept {
                    owner.resume_at = rule;
                }

                token await_resume() const noexcept { return value; }
            };

            token_read take() { return { *this, current }; }

            token_read expect(token_kind expected, message_id<0> message) {
                if (current.kind == expected) {
                    if (expected == identifier && current.text(source).starts_with("__")) report(msg::reserved_identifier);
                    return take();
                }
                report(message);
                return { *this, { expected, current.offset, 0 } };
            }

            void report(message_id<0> message) {
                if (has_lexical_error(current.kind)) {
                    return;
                }
                auto& diagnostics = output.syntax_diagnostics;
                // Several missing tokens may share one recovery point. Keep
                // the first expectation rather than a cascade at that byte.
                if (!diagnostics.empty() && diagnostics.back().span.offset == current.offset) {
                    return;
                }
                diagnostics.push_back({ span_of(current), output.language(message) });
            }

            node_id add(std::size_t start, syntax_value value) {
                const auto length = previous_end > start ? previous_end - start : 0;
                auto& nodes = output.tree.nodes;
                const node_id id{ nodes.size() };
                nodes.push_back({ { start, length }, std::move(value) });
                return id;
            }

            void publish_member(compilation_unit& unit, node_id member) {
                unit.members.push_back(member);
                if (on_member) on_member(file_index, member, output.tree.nodes);
            }

            external_declaration read_abi() {
                if (current.kind != string_literal) {
                    report(msg::expected_abi);
                    return { { current.offset, 0 }, external_abi::invalid };
                }
                std::string scratch;
                const auto name = current.string_value(source, scratch);
                if (name.empty() || name == "C") return { span_of(current), external_abi::c };
                if (name == "system") return { span_of(current), external_abi::system };
                report(msg::unsupported_abi);
                return { span_of(current), external_abi::invalid };
            }

            parse_task parse_compilation_unit();
            parse_task parse_enum();
            parser_task<source_span> parse_path(message_id<0> expected);
            parse_task parse_function(std::optional<external_declaration> external = std::nullopt);
            parse_task parse_variable();

            parse_task parse_statement();
            parse_task parse_block();
            parse_task parse_if();
            parse_task parse_while();
            parse_task parse_do_while();
            parse_task parse_for();
            parse_task parse_loop_jump();
            parse_task parse_return();
            parse_task parse_expression_statement();

            parse_task parse_expression(int minimum_precedence = assignment);
            parse_task parse_primary();
            parse_task parse_name_or_call();
        };

        parse_task parser::parse_compilation_unit() {
            compilation_unit unit;
            bool allow_namespace = true;
            bool allow_import = true;
            while (current.kind != end_of_file) {
                if (current.kind == semicolon) {
                    co_await take();
                    continue;
                }

                if (current.kind == namespace_keyword || current.kind == import_keyword) {
                    const bool is_import = current.kind == import_keyword;
                    if (is_import ? !allow_import : !allow_namespace) report(msg::misplaced_directive);
                    allow_namespace = false;
                    const auto keyword = co_await take();
                    const auto name = co_await parse_path(msg::expected_namespace);
                    publish_member(unit, add(keyword.offset, namespace_directive{ name, is_import }));
                    continue;
                }
                allow_namespace = allow_import = false;
                if (current.kind == enum_keyword) {
                    publish_member(unit, co_await parse_enum());
                    continue;
                }
                if (starts_function(current.kind)) {
                    publish_member(unit, co_await parse_function());
                    continue;
                }
                if (current.kind != extern_keyword) {
                    const auto start = current.offset;
                    publish_member(unit, co_await parse_statement());
                    // An inserted token does not advance past an unmatched delimiter.
                    if (current.offset == start) co_await take();
                    continue;
                }

                co_await take();
                const auto external = read_abi();
                if (current.kind == string_literal || current.kind == unterminated_string) co_await take();

                if (starts_function(current.kind)) {
                    publish_member(unit, co_await parse_function(external));
                    continue;
                }
                if (current.kind != open_brace) {
                    report(msg::expected_external_header);
                    continue;
                }

                // A group shares its ABI. Publish each signature as soon as it is complete.
                co_await take();
                while (starts_function(current.kind) || current.kind == semicolon) {
                    if (current.kind == semicolon) {
                        co_await take();
                        continue;
                    }
                    publish_member(unit, co_await parse_function(external));
                }
                co_await expect(close_brace, msg::expected_external_end);
            }
            previous_end = source.size();
            co_return add(0, std::move(unit));
        }

        parser_task<source_span> parser::parse_path(message_id<0> expected) {
            const auto first = co_await expect(identifier, expected);
            if (!first.length) co_return span_of(first);
            while (current.kind == dot) {
                co_await take();
                const auto part = co_await expect(identifier, msg::expected_member);
                if (!part.length) break;
            }
            co_return source_span{ first.offset, previous_end - first.offset };
        }

        parse_task parser::parse_enum() {
            const auto keyword = co_await take();
            const auto name = co_await expect(identifier, msg::expected_enum_name);
            co_await expect(open_brace, msg::expected_block);
            std::vector<source_span> members;
            do {
                const auto item = co_await expect(identifier, msg::expected_enumerator);
                if (item.length) members.push_back(span_of(item));
                if (current.kind != comma) break;
                co_await take();
            } while (current.kind != close_brace && current.kind != end_of_file);
            co_await expect(close_brace, msg::expected_block_end);
            co_return add(keyword.offset, enum_declaration{ span_of(name), std::move(members) });
        }

        parse_task parser::parse_function(std::optional<external_declaration> external) {
            const auto start = current.offset;
            bool pure = false;
            auto inlining = inline_policy::none;
            while (starts_function(current.kind) && current.kind != function_keyword) {
                if (current.kind == pure_keyword) {
                    if (pure || external) report(msg::invalid_function_modifier);
                    pure = true;
                } else {
                    if (inlining != inline_policy::none) report(msg::invalid_function_modifier);
                    inlining = current.kind == inline_keyword ? inline_policy::preferred : inline_policy::required;
                    if (external && inlining == inline_policy::required) report(msg::forceinline_body);
                }
                co_await take();
            }
            co_await expect(function_keyword, msg::expected_modified_function);
            const auto name = co_await expect(identifier, msg::expected_function_name);
            co_await expect(open_parenthesis, msg::expected_parameters);

            std::vector<parameter> parameters;
            while (current.kind != close_parenthesis && current.kind != end_of_file) {
                const auto parameter_name = co_await expect(identifier, msg::expected_parameter_name);
                co_await expect(colon, msg::expected_parameter_colon);
                const auto type = co_await parse_path(msg::expected_parameter_type);
                parameters.push_back({ span_of(parameter_name), type });
                if (current.kind != comma) {
                    break;
                }
                co_await take();
            }
            co_await expect(close_parenthesis, msg::expected_parameters_end);

            std::optional<source_span> return_type;
            if (current.kind == colon) {
                co_await take();
                return_type = co_await parse_path(msg::expected_result_type);
            }
            if (external && current.kind != open_brace) {
                co_return add(start, function_declaration{ span_of(name), std::move(parameters), return_type, *external, false, inlining });
            }
            if (external) report(msg::external_body);
            const auto body = co_await parse_block();
            co_return add(start, function_declaration{ span_of(name), std::move(parameters), return_type, body, pure, inlining });
        }

        parse_task parser::parse_variable() {
            const auto keyword = co_await take();
            const auto name = co_await expect(identifier, msg::expected_variable_name);
            std::optional<source_span> type;
            if (current.kind == colon) {
                co_await take();
                type = co_await parse_path(msg::expected_variable_type);
            }

            co_await expect(equals, msg::expected_initializer);
            const auto initializer = co_await parse_expression();
            co_return add(keyword.offset, variable_declaration{ keyword.kind, span_of(name), type, initializer });
        }

        parse_task parser::parse_statement() {
            switch (current.kind) {
                case open_brace: return parse_block();
                case let_keyword:
                case var_keyword: return parse_variable();

                case if_keyword: return parse_if();
                case while_keyword: return parse_while();
                case do_keyword: return parse_do_while();
                case for_keyword: return parse_for();

                case break_keyword:
                case continue_keyword: return parse_loop_jump();
                case return_keyword: return parse_return();
                default: return parse_expression_statement();
            }
        }

        parse_task parser::parse_block() {
            const auto opening = co_await expect(open_brace, msg::expected_block);
            block_statement block;
            // A new function is a recovery point for a missing closing brace.
            while (current.kind != close_brace && current.kind != end_of_file &&
                   !starts_function(current.kind) && current.kind != extern_keyword) {
                const auto start = current.offset;
                block.statements.push_back(co_await parse_statement());
                if (current.offset == start) {
                    co_await take();
                }
            }
            co_await expect(close_brace, msg::expected_block_end);
            co_return add(opening.offset, std::move(block));
        }

        parse_task parser::parse_if() {
            const auto keyword = co_await take();
            const auto condition = co_await parse_expression();
            const auto then_branch = co_await parse_statement();
            std::optional<node_id> else_branch;
            if (current.kind == else_keyword) {
                co_await take();
                else_branch = co_await parse_statement();
            }
            co_return add(keyword.offset, if_statement{ condition, then_branch, else_branch });
        }

        parse_task parser::parse_while() {
            const auto keyword = co_await take();
            const auto condition = co_await parse_expression();
            const auto body = co_await parse_statement();
            co_return add(keyword.offset, while_statement{ condition, body });
        }

        parse_task parser::parse_do_while() {
            const auto keyword = co_await take();
            const auto body = co_await parse_statement();
            co_await expect(while_keyword, msg::expected_while);
            const auto condition = co_await parse_expression();
            co_return add(keyword.offset, do_while_statement{ body, condition });
        }

        parse_task parser::parse_for() {
            const auto keyword = co_await take();
            co_await expect(open_parenthesis, msg::expected_for_header);
            const auto initializer = co_await parse_statement();
            co_await expect(colon, msg::expected_for_condition);
            const auto condition = co_await parse_expression();
            co_await expect(colon, msg::expected_for_update);
            const auto update = co_await parse_expression();
            co_await expect(close_parenthesis, msg::expected_for_end);
            const auto body = co_await parse_statement();
            co_return add(keyword.offset, for_statement{ initializer, condition, update, body });
        }

        parse_task parser::parse_loop_jump() {
            const auto keyword = co_await take();
            if (keyword.kind == break_keyword) {
                co_return add(keyword.offset, break_statement{});
            }
            co_return add(keyword.offset, continue_statement{});
        }

        parse_task parser::parse_return() {
            const auto keyword = co_await take();
            // The line index is still being assembled while parsing this file.
            const auto gap = source.substr(previous_end, current.offset - previous_end);
            const bool same_line = gap.find_first_of("\r\n") == std::string_view::npos;
            const bool ends_statement = current.kind == end_of_file || current.kind == close_brace || current.kind == semicolon;
            std::optional<node_id> expression;
            if (same_line && !ends_statement) {
                expression = co_await parse_expression();
            }
            co_return add(keyword.offset, return_statement{ expression });
        }

        parse_task parser::parse_expression_statement() {
            const auto start = current.offset;
            const auto expression = co_await parse_expression();
            co_return add(start, expression_statement{ expression });
        }

        precedence infix_precedence(token_kind kind) noexcept {
            switch (kind) {
                case equals:
                case plus_equals:
                case minus_equals:
                case star_equals:
                case slash_equals:
                case ampersand_equals:
                case pipe_equals:
                case hat_equals: return assignment;

                case token_kind::pipe:
                case double_pipe:
                case hat: return disjunction;

                case ampersand:
                case double_ampersand: return conjunction;

                case double_equals:
                case bang_equals:
                case less:
                case less_equals:
                case greater:
                case greater_equals: return comparison;

                case plus:
                case minus: return addition;

                case star:
                case slash: return multiplication;

                default: return not_an_operator;
            }
        }

        bool is_prefix_operator(token_kind kind) noexcept {
            return kind == plus || kind == minus || kind == bang || kind == tilde;
        }

        parse_task parser::parse_expression(int minimum_precedence) {
            const auto start = current.offset;
            node_id left;
            if (is_prefix_operator(current.kind)) {
                const auto operation = co_await take();
                const auto operand = co_await parse_expression(prefix);
                left = add(start, unary_expression{ operation.kind, operand, span_of(operation) });
            } else {
                left = co_await parse_primary();
            }

            while (true) {
                const auto level = infix_precedence(current.kind);
                if (level < minimum_precedence) {
                    co_return left;
                }

                // Assignment groups right to left. Only a bare name can be its target.
                if (level == assignment) {
                    if (!std::holds_alternative<name_expression>(output.tree[left].value)) {
                        report(msg::expected_target);
                    }
                    const auto operation = co_await take();
                    const auto value = co_await parse_expression(assignment);
                    left = add(start, assignment_expression{ left, operation.kind, value, span_of(operation) });
                } else {
                    const auto operation = co_await take();
                    const auto right = co_await parse_expression(level + 1);
                    left = add(start, binary_expression{ left, operation.kind, right, span_of(operation) });
                }
            }
        }

        parse_task parser::parse_primary() {
            const auto start = current.offset;
            switch (current.kind) {
                case identifier:
                    co_return co_await parse_name_or_call();
                case open_parenthesis: {
                    co_await take();
                    const auto expression = co_await parse_expression();
                    co_await expect(close_parenthesis, msg::expected_expression_end);
                    co_return add(start, parenthesized_expression{ expression });
                }
                case true_keyword:
                case false_keyword: {
                    const auto keyword = co_await take();
                    co_return add(start, literal_expression{ keyword.kind == true_keyword });
                }
                case number: {
                    const auto literal = co_await take();
                    co_return add(start, literal_expression{ literal.integer_value });
                }
                case string_literal: {
                    const auto literal = co_await take();
                    if (!literal.has_escapes) {
                        const source_span contents{ start + 1, literal.length - 2 };
                        co_return add(start, literal_expression{ contents });
                    }
                    std::string decoded;
                    (void)literal.string_value(source, decoded);
                    co_return add(start, literal_expression{ std::move(decoded) });
                }
                default:
                    if (has_lexical_error(current.kind)) {
                        co_await take();
                    } else {
                        // Leave delimiters for the enclosing rule to consume.
                        report(msg::expected_expression);
                    }
                    co_return add(start, error_expression{});
            }
        }

        parse_task parser::parse_name_or_call() {
            const auto first = co_await take();
            auto name = span_of(first);
            qualified_name_expression qualified{};
            while (current.kind == dot) {
                const auto separator = co_await take();
                const auto member = co_await expect(identifier, msg::expected_member);
                qualified = { name, separator.offset, span_of(member) };
                name.length = previous_end - name.offset;
                if (!member.length) break;
            }
            auto instruction = instruction_kind::none;
            if (first.text(source).starts_with("__")) {
                if (!qualified.qualifier.length && first.text(source) == "__fence" && current.kind == open_parenthesis) {
                    instruction = instruction_kind::fence;
                } else {
                    output.syntax_diagnostics.push_back({ span_of(first), output.language(msg::reserved_identifier) });
                }
            }
            if (current.kind != open_parenthesis) {
                if (qualified.qualifier.length) co_return add(name.offset, qualified);
                co_return add(name.offset, name_expression{});
            }

            co_await take();
            std::vector<node_id> arguments;
            while (current.kind != close_parenthesis && current.kind != end_of_file) {
                arguments.push_back(co_await parse_expression());
                if (current.kind != comma) {
                    break;
                }
                co_await take();
            }
            co_await expect(close_parenthesis, msg::expected_arguments_end);
            co_return add(name.offset, call_expression{ name, std::move(arguments), instruction });
        }
    } // namespace

    std::vector<parse_result> parse_members(
        std::span<const std::string_view> sources, lexer_options options, const member_consumer& on_member, const language_pack& language) {
        std::vector<parse_result> results(sources.size());
        std::deque<parser> parsers;
        for (std::size_t index = 0; index < sources.size(); ++index) {
            results[index].language = language;
            parsers.emplace_back(index, sources[index], results[index], on_member);
        }

        auto consume = [&](std::size_t index, token_cursor& cursor) {
            parsers[index].consume(cursor);
        };
        auto lexical = lex_sources(sources, consume, options);
        for (std::size_t index = 0; index < results.size(); ++index) {
            results[index].lexical = std::move(lexical[index]);
        }
        return results;
    }
} // namespace mamba::detail

namespace mamba {
    std::vector<parse_result> parse_sources(std::span<const std::string_view> sources, lexer_options options) {
        return parse_sources(sources, options, {});
    }

    std::vector<parse_result> parse_sources(std::span<const std::string_view> sources, lexer_options options, const language_pack& language) {
        return detail::parse_members(sources, options, {}, language);
    }
} // namespace mamba
