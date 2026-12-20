#include <code_analysis/parser/parser.h>

#include <messages.h>
#include <boost/nowide/utf/utf.hpp>
#include <charconv>

#include <code_analysis/binding/namespaces.h>
#include <code_analysis/binding/types.h>
#include <code_analysis/lexer/scan.h>
#include <code_analysis/parser/instructions.h>
#include <code_analysis/parser/parse_members.h>
#include <code_analysis/parser/parse_task.h>

#include <algorithm>
#include <bit>
#include <deque>
#include <unordered_map>
#include <utility>

namespace mamba::detail {
    namespace {
        using enum token_kind;

        source_span span_of(const token& item) noexcept {
            return { item.offset, item.length };
        }

        // Native library names become linker options. Never accept paths or flags.
        bool valid_library_name(std::string_view name) {
            return !name.empty() && is_identifier_byte(name.front()) && std::ranges::all_of(name, [](char c) {
                return is_identifier_byte(c) || c == '.' || c == '+' || c == '-';
            });
        }

        std::optional<std::uint32_t> decode_character(std::string_view text) {
            using namespace boost::nowide::utf;
            if (text.empty()) return std::nullopt;
            if (text.front() != '\\') {
                auto cursor = text.begin();
                const auto value = utf_traits<char>::decode(cursor, text.end());
                if (cursor != text.end() || !is_valid_codepoint(value)) return std::nullopt;
                return value;
            }

            if (text.size() < 2) return std::nullopt;
            const auto escape = text[1];
            if (escape == 'x' || escape == 'u' || escape == 'U') {
                text.remove_prefix(2);
                if ((escape == 'u' && text.size() != 4) || (escape == 'U' && text.size() != 8)) return std::nullopt;
                std::uint32_t value{};
                const auto end = text.data() + text.size();
                const auto parsed = std::from_chars(text.data(), end, value, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != end) return std::nullopt;
                if (escape != 'x' && !is_valid_codepoint(value)) return std::nullopt;
                return value;
            }
            if (text.size() != 2) return std::nullopt;
            switch (escape) {
                case '\\': case '\'': case '"': return escape;
                case '0': return 0;
                case 'a': return '\a';
                case 'b': return '\b';
                case 'f': return '\f';
                case 'n': return '\n';
                case 'r': return '\r';
                case 't': return '\t';
                case 'v': return '\v';
                default: return std::nullopt;
            }
        }

        // C literals use character escapes. Each escape contributes one
        // scalar, which is then encoded at the requested code-unit width.
        bool decode_c_string(std::string_view text, std::string& result) {
            while (!text.empty()) {
                const auto slash = text.find('\\');
                result.append(text.substr(0, slash));
                if (slash == text.npos) break;
                text.remove_prefix(slash);
                if (text.size() < 2) return false;
                const auto size = text[1] == 'u' ? 6u : text[1] == 'U' ? 10u : text[1] == 'x' ? 4u : 2u;
                if (text.size() < size) return false;
                const auto scalar = decode_character(text.substr(0, size));
                if (!scalar) return false;
                boost::nowide::utf::utf_traits<char>::encode(*scalar, std::back_inserter(result));
                text.remove_prefix(size);
            }
            return result.find('\0') == result.npos;
        }

        instruction_kind text_method(std::string_view name) {
            if (name == "size") return instruction_kind::text_size;
            if (name == "byte_size") return instruction_kind::text_bytes;
            if (name == "empty") return instruction_kind::text_empty;
            if (name == "code_units") return instruction_kind::text_units;
            if (name == "is_boundary") return instruction_kind::text_boundary;
            if (name == "slice") return instruction_kind::text_slice;
            return instruction_kind::none;
        }

        // Wide literals use native code units. UTF-8 literals can continue
        // borrowing the original source bytes when they have no escapes.
        template<class Unit>
        bool encode_literal(std::string_view bytes, std::string& result) {
            using namespace boost::nowide::utf;
            auto cursor = bytes.begin();
            while (cursor != bytes.end()) {
                const auto scalar = utf_traits<char>::decode(cursor, bytes.end());
                if (!is_valid_codepoint(scalar)) return false;
                if constexpr (sizeof(Unit) != 1) {
                    Unit units[2];
                    const auto end = utf_traits<Unit>::encode(scalar, units);
                    result.append(reinterpret_cast<const char*>(units), (end - units) * sizeof(Unit));
                }
            }
            return true;
        }

        bool starts_function(token_kind kind) {
            return kind == static_keyword || kind == noalloc_keyword || kind == isolated_keyword || kind == noreturn_keyword || kind == nodiscard_keyword ||
                   kind == unsafe_keyword || kind == constexpr_keyword || kind == consteval_keyword || kind == function_keyword || kind == pure_keyword || kind == noexcept_keyword || kind == inline_keyword || kind == forceinline_keyword;
        }

        bool has_lexical_error(token_kind kind) noexcept {
            return kind == bad_token || kind == invalid_integer || kind == invalid_floating || kind == unterminated_string || kind == unterminated_character;
        }

        // Higher levels bind more tightly. Assignment is the lowest valid level.
        enum precedence {
            not_an_operator,
            assignment,
            fallback_precedence,
            disjunction,
            conjunction,
            comparison,
            shift,
            addition,
            multiplication,
            prefix
        };

        precedence infix_precedence(token_kind kind) noexcept;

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
            std::deque<token> lookahead;
            std::vector<instruction_set> instruction_sets;
            std::vector<std::string_view> local_names;
            std::span<const template_pattern> active_patterns;
            std::string_view active_parameter_pack;
            // Reserve a receiver before the arguments so resolving a call to
            // a later sibling method preserves expression postorder.
            std::vector<std::pair<node_id, node_id>>* sibling_calls = nullptr;

            bool type_parameter(std::string_view name) const {
                return std::ranges::any_of(active_patterns, [&](const auto& pattern) {
                    const auto spelling = pattern.spelling.text(source);
                    return (!pattern.value_type || pattern.value_type->text(source).contains('<')) && spelling.substr(0, spelling.find_first_of("* \t\n\r")) == name;
                });
            }
            std::span<const token> machine_tokens;
            bool machine_body = false;
            std::size_t previous_end = 0;
            std::size_t value_returns = 0;
            unsigned constant_blocks = 0;
            unsigned unsafe_depth = 0;
            token_kind previous_kind = end_of_file;

            // Replay a single machine argument or body without consuming the
            // next token from the surrounding compilation unit.
            struct buffered_input {
                parser& owner;
                std::vector<token> tokens;
                token next;
                std::size_t end;
                token_kind kind;

                buffered_input(parser& owner, std::vector<token>& input) :
                    owner(owner), tokens(std::move(input)), next(owner.current), end(owner.previous_end), kind(owner.previous_kind) {
                    owner.current = tokens.front();
                    owner.machine_tokens = std::span(tokens).subspan(1);
                    owner.previous_end = owner.current.offset;
                    owner.previous_kind = end_of_file;
                }

                ~buffered_input() {
                    owner.machine_tokens = {};
                    owner.current = next;
                    owner.previous_end = end;
                    owner.previous_kind = kind;
                }
            };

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
                    owner.previous_kind = value.kind;
                    if (value.kind == throw_keyword || value.kind == try_keyword || value.kind == noexcept_keyword) owner.output.has_exception_syntax = true;
                    if (value.kind == noexcept_keyword || value.kind == constexpr_keyword || value.kind == consteval_keyword) owner.output.has_constant_evaluation = true;
                    if (!owner.machine_tokens.empty()) {
                        owner.current = owner.machine_tokens.front();
                        owner.machine_tokens = owner.machine_tokens.subspan(1);
                        return true;
                    }
                    if (!owner.lookahead.empty()) {
                        owner.current = owner.lookahead.front();
                        owner.lookahead.pop_front();
                        return true;
                    }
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
                    if (expected == identifier && current.text(source).starts_with("__")) output.warn_reserved_identifier(current);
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
                if (!diagnostics.empty() && diagnostics.back().span.offset == current.offset &&
                    diagnostics.back().severity == diagnostic_severity::error) {
                    return;
                }
                diagnostics.push_back({ span_of(current), output.language(message) });
            }

            bool line_break_before_current() const {
                // The lexer may still be assembling this file's line index.
                const auto gap = source.substr(previous_end, current.offset - previous_end);
                return gap.find_first_of("\r\n") != std::string_view::npos;
            }

            void require_separator() {
                if (current.kind == end_of_file || current.kind == close_brace || current.kind == semicolon) return;
                // An unbraced if may have consumed its separator while looking for else.
                if (previous_kind == semicolon || line_break_before_current()) return;
                report(msg::expected_separator);
            }

            node_id add(std::size_t start, syntax_value value) {
                const auto length = previous_end > start ? previous_end - start : 0;
                auto& nodes = output.tree.nodes;
                const node_id id{ nodes.size() };
                nodes.push_back({ { start, length }, std::move(value), unsafe_depth != 0 });
                return id;
            }

            void publish_member(compilation_unit& unit, node_id member) {
                if (previous_kind != close_brace) require_separator();
                unit.members.push_back(member);
                if (on_member) on_member(file_index, member, output.tree.nodes);
            }

            external_declaration read_abi() {
                if (current.kind != string_literal || current.text(source).front() != '"') {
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

            std::shared_ptr<const native_import> read_native_import(bool block, import_mode mode) {
                const auto literal = current.text(source);
                if (literal.front() != '"' || current.has_escapes) {
                    report(msg::expected_native_import);
                    return {};
                }
                const auto path = literal.substr(1, literal.size() - 2);
                const auto separator = path.find('!');
                const auto library = path.substr(0, separator);
                if (!valid_library_name(library)) {
                    report(msg::invalid_import_library);
                    return {};
                }
                if (block && separator != path.npos) {
                    report(msg::import_block_library);
                    return {};
                }
                const auto symbol = separator == path.npos ? std::string_view{} : path.substr(separator + 1);
                const auto symbol_byte = [](char c) { return is_identifier_byte(c) || std::string_view(".$?@-").contains(c); };
                if (!block && (symbol.empty() || symbol.starts_with("llvm.") || !std::ranges::all_of(symbol, symbol_byte))) {
                    report(msg::invalid_import_symbol);
                    return {};
                }
                return std::make_shared<native_import>(std::string(library), std::string(symbol), mode);
            }

            parser_task<std::string_view> parse_link() {
                co_await take();
                if (current.kind != string_literal) {
                    report(msg::expected_link_library);
                    if (current.kind == unterminated_string) co_await take();
                    co_return std::string_view{};
                }
                const auto literal = current.text(source);
                const auto name = literal.substr(1, literal.size() - 2);
                const bool valid = literal.front() == '"' && !current.has_escapes && valid_library_name(name);
                if (!valid) report(msg::invalid_import_library);
                co_await take();
                co_return valid ? name : std::string_view{};
            }

            parse_task parse_compilation_unit();
            parse_task parse_concept();
            parse_task parse_interface(compilation_unit& unit, bool structural);
            parser_task<constraint_ptr> parse_constraint(bool list);
            node_id query_node(std::size_t start, constraint_ptr query) {
                const auto id = add(start, literal_expression{ false });
                output.tree.nodes[id.index].query = std::move(query);
                return id;
            }
            parse_task parse_register_scope(machine::architecture& arch);
            parse_task parse_write_argument(machine::write_argument& argument);
            parse_task parse_machine_body(machine::body& code, const machine::name& target, const machine::name& name, const std::vector<machine::operand>& operands, const std::optional<machine::name>& result, bool instruction);
            parse_task parse_native_type(compilation_unit& unit);
            bool layout_modifier() const {
                return current.kind == identifier && (current.text(source) == "pack" || current.text(source) == "alignas");
            }
            parser_task<bool> starts_layout();
            parse_task parse_scalar();
            parser_task<decimal_bound> parse_bound();
            parser_task<contract_operand> parse_operand(std::span<const parameter> parameters, bool postcondition);
            parse_task parse_enum();
            parser_task<source_span> parse_path(message_id<0> expected, bool type_position = true, scalar_declaration* named = nullptr);
            parser_task<source_span> parse_function_type(bool allow_grouped_pointer = false);
            parser_task<bool> starts_lambda();
            parse_task parse_lambda(std::size_t start, bool explicit_parameters = true, bool trailing = false);
            bool in_constraint = false;
            bool trailing_lambda() const {
                return current.kind == open_brace && !machine_body && machine_tokens.empty() && !in_constraint && !line_break_before_current();
            }
            parse_task parse_function(std::optional<external_declaration> external = std::nullopt, bool interface_member = false);
            enum class line_mode { statement, parenthesized, template_argument, match_label };
            parser_task<token_kind> next_kind() {
                if (!machine_tokens.empty()) co_return machine_tokens.front().kind;
                if (!lookahead.empty()) co_return lookahead.front().kind;
                const auto end = previous_end;
                const auto kind = previous_kind;
                const auto saved = co_await take();
                lookahead.push_front(current);
                current = saved;
                previous_end = end;
                previous_kind = kind;
                co_return lookahead.front().kind;
            }

            parser_task<bool> starts_template_call(bool allow_concept);
            parser_task<bool> starts_pointer_cast(bool layout = false);
            parser_task<bool> layout_type_only();
            parser_task<template_pattern> parse_pattern();
            parser_task<std::vector<template_pattern>> parse_patterns(bool record = false);
            parse_task parse_variable(line_mode mode);
            parse_task parse_constant_statement(std::size_t start, line_mode mode);
            parse_task parse_local_constant(line_mode mode) {
                const auto keyword = co_await take();
                co_return co_await parse_constant_statement(keyword.offset, mode);
            }

            parse_task parse_statement(line_mode mode = line_mode::statement, bool in_block = false);
            parser_task<bool> read_instruction(assembly_expression& code);
            parse_task parse_control_body();
            parse_task parse_block();
            parse_task parse_block_contents(std::size_t start, bool closure = false);
            parse_task parse_unsafe_block();
            parse_task parse_if();
            parser_task<bool> starts_match();
            parse_task parse_match(match_form form);
            node_id implicit_reference(source_span subject);
            parse_task parse_match_test(source_span subject);
            parser_task<std::vector<node_id>> parse_match_fields(source_span subject);
            parse_task parse_return_value(std::size_t start);
            parse_task parse_while();
            parse_task parse_do_while();
            parse_task parse_for();
            token_read for_separator(message_id<0> message);
            parse_task parse_iteration(source_span keyword, source_span element);
            parse_task parse_iteration_body(source_span element);
            parse_task parse_range_iteration(source_span keyword, source_span element, node_id first);
            parse_task parse_loop_jump();
            parse_task parse_return();
            parse_task parse_throw();
            parse_task parse_try(line_mode mode, bool statement, bool allow_fallback = true);
            parse_task parse_value_block();
            parse_task parse_expression_statement(line_mode mode, bool in_block);

            parse_task parse_expression(int minimum_precedence = assignment, line_mode mode = line_mode::statement);
            parse_task parse_primary(line_mode mode);
            parse_task parse_name_or_call(line_mode mode);
            parser_task<std::vector<node_id>> parse_call_templates(bool allow_concept = false);
            parse_task parse_arguments(std::size_t start, call_expression call, bool allow_trailing = true);
            parse_task parse_method(std::size_t start, node_id receiver, source_span member, std::vector<node_id> templates);
        };

        parse_task parser::parse_register_scope(machine::architecture& arch) {
            // A register is a compile-time identity, distinct from its encoding.
            // Bind the arrays in an isolated scope using ordinary val initializers.
            output.has_constant_evaluation = true;
            block_statement scope;
            scope.architecture_scope = true;
            std::unordered_map<std::string_view, unsigned> encodings;
            for (std::size_t i = 0; i < arch.registers.size(); ++i) {
                auto& reg = arch.registers[i];
                if (reg.alias && !reg.encoding) {
                    const auto parent = encodings.find(reg.alias->parent.text);
                    if (parent != encodings.end()) reg.encoding = parent->second;
                }
                if (reg.encoding) encodings.emplace(reg.id.text, *reg.encoding);
                const auto span = reg.id.span;
                const node_id value{ output.tree.nodes.size() };
                output.tree.nodes.push_back({ span, literal_expression{ register_literal{ i, reg.encoding } } });
                reg.declaration = { output.tree.nodes.size() };
                scope.statements.push_back(reg.declaration);
                output.tree.nodes.push_back({ reg.span, variable_declaration{ val_keyword, span, {}, value, true } });
            }
            for (auto& group : arch.groups) {
                buffered_input input(*this, group.tokens);
                group.initializer = co_await parse_expression();
                if (current.kind != end_of_file) report(msg::expected_separator);
                group.declaration = add(group.id.span.offset, variable_declaration{ val_keyword, group.id.span, {}, group.initializer, true });
                scope.statements.push_back(group.declaration);
            }
            co_return add(arch.id.span.offset, std::move(scope));
        }

        parse_task parser::parse_write_argument(machine::write_argument& argument) {
            buffered_input input(*this, argument.tokens);
            output.has_constant_evaluation = true;
            const auto start = current.offset;
            argument.expression = co_await parse_expression(assignment, line_mode::parenthesized);
            if (current.kind != end_of_file) report(msg::expected_arguments_end);
            co_return add(start, expression_statement{ argument.expression, true });
        }

        parse_task parser::parse_machine_body(machine::body& code, const machine::name& target, const machine::name& name, const std::vector<machine::operand>& operands, const std::optional<machine::name>& result, bool instruction) {
            buffered_input input(*this, code.tokens);
            machine_body = true;
            const auto block = co_await parse_block();
            if (current.kind != end_of_file) report(msg::machine_syntax);
            machine_body = false;

            function_declaration fn{ name.span, {}, {}, block };
            fn.machine_target = target.text;
            fn.is_instruction = instruction;
            fn.evaluation = evaluation_policy::immediate;
            if (result) fn.return_type = result->span;
            for (const auto& operand : operands) {
                fn.parameters.push_back({ operand.id.span, operand.type.span, true, operand.type.text, operand.direction == machine::access::temporary });
            }
            code.function = add(name.span.offset, std::move(fn));
            co_return *code.function;
        }

        parse_task parser::parse_compilation_unit() {
            compilation_unit unit;
            bool allow_namespace = true;
            bool allow_import = true;
            while (current.kind != end_of_file) {
                if (current.kind == semicolon) {
                    co_await take();
                    continue;
                }

                if (current.kind == identifier && current.text(source) == "link") {
                    const auto next = co_await next_kind();
                    if (next == string_literal || next == unterminated_string) {
                        if (!allow_import) report(msg::misplaced_directive);
                        allow_namespace = false;
                        if (const auto library = co_await parse_link(); !library.empty()) unit.link_libraries.emplace_back(library);
                        require_separator();
                        continue;
                    }
                }
                if (current.kind == namespace_keyword || current.kind == import_keyword) {
                    const bool is_import = current.kind == import_keyword;
                    if (is_import ? !allow_import : !allow_namespace) report(msg::misplaced_directive);
                    allow_namespace = false;
                    const auto keyword = co_await take();
                    const auto name = co_await parse_path(msg::expected_namespace, false);
                    // The driver supplies the declarations behind header imports.
                    const bool cpp = is_import && name.text(source) == "cpp";
                    if (is_import && (cpp || name.text(source) == "C") && current.kind == string_literal) {
                        if (current.text(source).front() != '"' || current.length <= 2 || current.has_escapes)
                            report(cpp ? msg::cpp_header_path : msg::c_header_path);
                        co_await take();
                        if (!cpp && current.kind == identifier && current.text(source) == "link" && !line_break_before_current()) {
                            if (const auto library = co_await parse_link(); !library.empty()) unit.link_libraries.emplace_back(library);
                        }
                    } else if (cpp && current.kind == less) {
                        const auto start = (co_await take()).offset + 1;
                        const auto end = source.find_first_of(">\r\n", start);
                        if (end == source.npos || source[end] != '>' || end == start) report(msg::cpp_header_path);
                        while (current.kind != end_of_file && current.offset < end) co_await take();
                        if (current.kind == greater) co_await take();
                    }
                    if (const auto target = instruction_namespace(path_name(name.text(source))); target && !std::ranges::contains(instruction_sets, *target))
                        instruction_sets.push_back(*target);
                    publish_member(unit, add(keyword.offset, namespace_directive{ name, is_import }));
                    continue;
                }
                allow_namespace = allow_import = false;
                if (current.kind == identifier && machine::starts_declaration(source, current)) {
                    // Stop streaming ordinary member bindings across a machine body.
                    // Buffer one declaration across chunk boundaries. A nested hook
                    // has its own braces and never publishes an ordinary function.
                    std::vector<token> tokens;
                    unsigned depth = 0;
                    unsigned signature_parentheses = 0;
                    while (current.kind != end_of_file) {
                        if (!depth && (starts_function(current.kind) || current.kind == semicolon || current.kind == close_brace)) break;
                        const auto part = co_await take();
                        tokens.push_back(part);
                        // A write-mode expression can contain an array literal
                        // before the instruction's opening brace.
                        if (!depth && part.kind == open_parenthesis) ++signature_parentheses;
                        if (!depth && part.kind == close_parenthesis && signature_parentheses) --signature_parentheses;
                        if (part.kind == open_brace) ++depth;
                        if (part.kind == close_brace && --depth == 0 && !signature_parentheses) break;
                    }
                    tokens.push_back({ end_of_file, current.offset, 0 });
                    const auto arch_count = output.machines.architectures.size();
                    const auto ins_count = output.machines.instructions.size();
                    machine::parse_declaration(output, source, tokens);
                    if (output.machines.architectures.size() != arch_count) {
                        auto& arch = output.machines.architectures.back();
                        for (auto& reg : arch.registers) {
                            if (reg.mode) unit.members.push_back(co_await parse_write_argument(*reg.mode));
                        }
                        if (!arch.groups.empty() || !arch.registers.empty()) unit.members.push_back(co_await parse_register_scope(arch));
                        for (auto& hook : arch.hooks) {
                            if (hook.code.tokens.empty()) continue;
                            unit.members.push_back(co_await parse_machine_body(hook.code, arch.id, hook.id, hook.parameters, hook.result, false));
                            machine::inspect_body(hook, output.tree, source);
                        }
                    } else if (output.machines.instructions.size() != ins_count) {
                        auto& ins = output.machines.instructions.back();
                        for (auto& operand : ins.operands) {
                            if (operand.mode) unit.members.push_back(co_await parse_write_argument(*operand.mode));
                        }
                        unit.members.push_back(co_await parse_machine_body(ins.code, ins.target, ins.id, ins.operands, {}, true));
                        machine::inspect_body(ins, output.tree, source);
                    }
                    continue;
                }
                if (current.kind == identifier && current.text(source) == "concept" && (co_await next_kind()) == identifier) {
                    if (!lookahead.empty() && lookahead.front().text(source) == "interface") {
                        co_await take();
                        co_await parse_interface(unit, true);
                    } else co_await parse_concept();
                    continue;
                }
                if (current.kind == identifier && current.text(source) == "interface" && (co_await next_kind()) == identifier) {
                    co_await parse_interface(unit, false);
                    continue;
                }
                if (current.kind == identifier && (current.text(source) == "distinct" || current.text(source) == "using") &&
                    (co_await next_kind()) == identifier) {
                    publish_member(unit, co_await parse_scalar());
                    continue;
                }
                if (current.kind == struct_keyword ||
                    (current.kind == identifier && current.text(source) == "copy" && (co_await next_kind()) == struct_keyword) ||
                    (layout_modifier() && (co_await starts_layout())) ||
                    (current.kind == identifier && (current.text(source) == "class" || current.text(source) == "union") && (co_await next_kind()) == identifier)) {
                    publish_member(unit, co_await parse_native_type(unit));
                    continue;
                }
                if (current.kind == enum_keyword) {
                    publish_member(unit, co_await parse_enum());
                    continue;
                }
                const bool query = current.kind == noexcept_keyword && (co_await next_kind()) == open_parenthesis;
                bool modified = false;
                if (current.kind == identifier && (current.text(source) == "private" || current.text(source) == "public" ||
                                                   current.text(source) == "constant_time" || current.text(source) == "naked")) {
                    const auto next = co_await next_kind();
                    modified = starts_function(next) || (next == identifier && !lookahead.empty() &&
                                                         (lookahead.front().text(source) == "constant_time" || lookahead.front().text(source) == "naked"));
                }
                if (modified || (!query && starts_function(current.kind))) {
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
                auto external = read_abi();
                if (current.kind == string_literal || current.kind == unterminated_string) co_await take();
                const bool dynamic = current.kind == identifier && current.text(source) == "dynamic";
                if (dynamic || current.kind == import_keyword) {
                    if (dynamic) {
                        output.has_exception_syntax = true;
                        co_await take();
                    }
                    co_await expect(import_keyword, msg::expected_dynamic_import);
                    auto mode = dynamic ? import_mode::dynamic : import_mode::linked;
                    if (dynamic && current.kind == question) {
                        mode = import_mode::optional;
                        co_await take();
                    }
                    if (current.kind == string_literal) {
                        const bool block = (co_await next_kind()) == open_brace;
                        external.imported = read_native_import(block, mode);
                        co_await take();
                    } else {
                        report(msg::expected_native_import);
                        if (current.kind == unterminated_string) co_await take();
                    }
                }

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

        parser_task<source_span> parser::parse_function_type(bool allow_grouped_pointer) {
            const auto start = current.offset;
            function_type_syntax type{ {}, external_abi::c, {}, {} };
            if (current.kind == extern_keyword) {
                co_await take();
                type.abi = read_abi().abi;
                if (current.kind == string_literal) co_await take();
            }
            co_await expect(open_parenthesis, msg::function_type_parameters);
            bool grouped = allow_grouped_pointer;
            while (current.kind != close_parenthesis && current.kind != end_of_file) {
                // Parameter names document a type but do not participate in its identity.
                if (current.kind == identifier && (co_await next_kind()) == colon) {
                    grouped = false;
                    co_await take();
                    co_await take();
                }
                const auto parameter = co_await parse_path(msg::expected_parameter_type);
                type.parameters.push_back(parameter);
                if (current.kind != comma) break;
                grouped = false;
                co_await take();
            }
            co_await expect(close_parenthesis, msg::expected_parameters_end);
            if (grouped && current.kind != minus && type.parameters.size() == 1 &&
                pointer_spelling(path_name(type.parameters.front().text(source))))
                co_return type.parameters.front();
            if (current.kind == minus) {
                const auto dash = co_await take();
                if (current.kind != greater || current.offset != dash.offset + dash.length) report(msg::function_type_arrow);
                if (current.kind == greater) co_await take();
            } else report(msg::function_type_arrow);
            type.result = co_await parse_path(msg::expected_result_type);
            const source_span span{ start, previous_end > start ? previous_end - start : 0 };
            type.span = span;
            output.tree.function_types.push_back(std::move(type));
            co_return span;
        }

        parser_task<source_span> parser::parse_path(message_id<0> expected, bool type_position, scalar_declaration* named) {
            const bool compound = type_position && (!named || named->kind != scalar_kind::distinct);
            if (compound && (current.kind == open_parenthesis || current.kind == extern_keyword))
                co_return co_await parse_function_type();
            const auto start = current.offset;
            auto qualifier = [&] {
                return current.kind == identifier && (current.text(source) == "view" || current.text(source) == "volatile");
            };
            if (compound) while (qualifier()) co_await take();
            const auto first = co_await expect(identifier, expected);
            if (!first.length) co_return span_of(first);
            const auto name = first.text(source);
            if (type_position && (name == "bitint" || name == "ubitint") && current.kind == open_parenthesis) {
                co_await take();
                if (current.kind == identifier && !active_patterns.empty()) co_await take();
                else co_await expect(number, msg::integer_width);
                co_await expect(close_parenthesis, msg::expected_parameters_end);
            }
            while (current.kind == dot) {
                co_await take();
                const auto part = co_await expect(identifier, msg::expected_member);
                if (!part.length) break;
            }
            if (compound) {
                if (current.kind == less) {
                    unsigned depth = 1;
                    co_await take();
                    while (depth && current.kind != end_of_file && current.kind != open_brace &&
                           current.kind != close_brace && current.kind != semicolon) {
                        if (current.kind == less) ++depth;
                        if (current.kind == greater_equals && depth == 1) {
                            ++current.offset;
                            --current.length;
                            current.kind = equals;
                            previous_end = current.offset;
                            --depth;
                            break;
                        }
                        if (current.kind == shift_right && depth == 1) {
                            ++current.offset;
                            --current.length;
                            current.kind = greater;
                            previous_end = current.offset;
                            --depth;
                            break;
                        }
                        if (current.kind == shift_right && depth >= 2) {
                            --depth;
                            ++current.offset;
                            --current.length;
                            current.kind = greater;
                            previous_end = current.offset;
                        }
                        if (current.kind == greater) --depth;
                        co_await take();
                    }
                    if (depth) report(msg::expected_template_end);
                }
                bool pointer = false;
                while (current.kind == star || (pointer && qualifier() && !line_break_before_current())) {
                    if (current.kind == identifier && current.text(source) == "view" && (co_await next_kind()) == function_keyword) break;
                    pointer = true;
                    co_await take();
                }
                // A declaration may have no space between the last '*' and '='.
                if (current.kind == star_equals) {
                    ++current.offset;
                    --current.length;
                    current.kind = equals;
                    previous_end = current.offset;
                }
                if (current.kind == open_bracket) {
                    const auto base_end = previous_end;
                    co_await take();
                    // A single extent belongs to the type. Only a range declares a named scalar.
                    if (named && !(current.kind == number && (co_await next_kind()) == close_bracket)) {
                        named->kind = scalar_kind::range;
                        if (current.kind != range_closed) named->lower = co_await parse_bound();
                        co_await expect(range_closed, msg::invalid_range);
                        if (current.kind != close_bracket) named->upper = co_await parse_bound();
                        co_await expect(close_bracket, msg::expected_subscript_end);
                        co_return source_span{ start, base_end - start };
                    }
                    if (current.kind == identifier && !active_patterns.empty()) co_await take();
                    else co_await expect(number, msg::fixed_length);
                    co_await expect(close_bracket, msg::expected_subscript_end);
                }
                if (current.kind == question) co_await take();
            }
            co_return source_span{ start, previous_end - start };
        }

        parser_task<decimal_bound> parser::parse_bound() {
            if (current.kind == identifier && is_integer(lookup_type(current.text(source)))) {
                const auto qualifier = co_await take();
                const auto separator = co_await expect(dot, msg::contract_number);
                if (!separator.length) co_return decimal_bound{};
                const auto member = co_await expect(identifier, msg::expected_member);
                const auto span = member.length ? span_of(member) : source_span{ separator.offset + 1, 0 };
                output.integer_bound_names.push_back({ span_of(qualifier), separator.offset, span });
                const auto spelling = qualifier.text(source);
                if (const auto value = integer_limit(lookup_type(spelling), span.text(source))) co_return *value;
                if (member.length) output.syntax_diagnostics.push_back({ span, output.language(msg::unknown_member, spelling, span.text(source)) });
                co_return decimal_bound{};
            }
            const bool negative = current.kind == minus;
            if (negative) co_await take();
            const auto digits = co_await expect(number, msg::contract_number);
            std::uint64_t value = 0;
            if (digits.length) {
                const auto text = digits.text(source);
                const auto end = text.data() + text.size();
                const auto parsed = std::from_chars(text.data(), end, value);
                if (parsed.ec != std::errc{} || parsed.ptr != end) report(msg::contract_number);
            }
            co_return decimal_bound{ value, negative };
        }

        parse_task parser::parse_scalar() {
            const auto keyword = co_await take();
            const auto name = co_await expect(identifier, msg::expected_native_name);
            co_await expect(equals, msg::expected_initializer);
            const bool distinct = keyword.text(source) == "distinct";
            scalar_declaration decl{ span_of(name), {}, distinct ? scalar_kind::distinct : scalar_kind::alias, {}, {} };
            decl.base = co_await parse_path(msg::expected_variable_type, true, &decl);
            co_return add(keyword.offset, std::move(decl));
        }

        parser_task<contract_operand> parser::parse_operand(std::span<const parameter> parameters, bool postcondition) {
            if (current.kind != identifier) {
                const auto literal = co_await parse_bound();
                co_return contract_operand{ literal };
            }
            const auto name = current.text(source);
            const auto next = co_await next_kind();
            if (next == dot && is_integer(lookup_type(name))) {
                const auto limit = co_await parse_bound();
                co_return contract_operand{ limit };
            }
            if (next == open_parenthesis || next == dot) {
                const auto path = co_await parse_path(msg::contract_operand, false);
                if (current.kind != open_parenthesis) {
                    report(msg::contract_operand);
                    co_return contract_operand{ decimal_bound{} };
                }
                const auto first = output.tree.nodes.size();
                const auto root = co_await parse_arguments(path.offset, call_expression{ path, {} }, false);
                for (auto i = first; i <= root.index; ++i) {
                    auto& node = output.tree.nodes[i];
                    if (auto* call = std::get_if<call_expression>(&node.value)) {
                        call->contract = true;
                        if (call->method || call->invoke_value || call->instruction != instruction_kind::none)
                            report(msg::contract_operand);
                    } else if (auto* ref = std::get_if<name_expression>(&node.value)) {
                        const auto text = node.span.text(source);
                        ref->contract_result = postcondition && text == "result";
                        if (!ref->contract_result && !std::ranges::any_of(parameters, [&](const auto& p) { return p.name.text(source) == text; }))
                            report(msg::contract_operand);
                    } else if (const auto* path = std::get_if<qualified_name_expression>(&node.value)) {
                        if (!integer_limit(lookup_type(path->qualifier.text(source)), path->member.text(source))) report(msg::contract_operand);
                    } else if (const auto* unary = std::get_if<unary_expression>(&node.value)) {
                        if (unary->operation != minus && unary->operation != plus) report(msg::contract_operand);
                    } else if (!std::holds_alternative<literal_expression>(node.value) &&
                               !std::holds_alternative<parenthesized_expression>(node.value)) report(msg::contract_operand);
                }
                co_return contract_operand{ contract_call{ root, std::string(output.tree[root].span.text(source)) } };
            }
            if (postcondition && name == "result") {
                co_await take();
                co_return contract_operand{ result_operand{} };
            }
            for (std::size_t i = 0; i < parameters.size(); ++i) {
                if (parameters[i].name.text(source) != name) continue;
                co_await take();
                co_return contract_operand{ i };
            }
            report(msg::contract_operand);
            co_await take();
            co_return contract_operand{ decimal_bound{} };
        }

        void insert_receiver(function_declaration& fn, source_span type, bool is_class) {
            const auto borrow = is_class ? borrow_kind::none :
                fn.receiver_access == borrow_kind::view ? borrow_kind::view : borrow_kind::mut;
            fn.parameters.insert(fn.parameters.begin(), parameter{ { fn.name.offset, 0 }, type, false, {}, false, borrow });
            for (auto& param : fn.parameters)
                if (param.default_from) ++*param.default_from;
            // Contracts were parsed against the explicit parameter list.
            for (auto& condition : fn.contracts.conditions) {
                if (auto* i = std::get_if<std::size_t>(&condition.left)) ++*i;
                if (auto* i = std::get_if<std::size_t>(&condition.right)) ++*i;
                if (condition.guard) ++condition.guard->parameter;
            }
            for (auto& access : fn.contracts.memory) {
                ++access.pointer;
                if (access.other) ++*access.other;
                if (auto* i = std::get_if<std::size_t>(&access.extent)) ++*i;
            }
            for (auto& ownership : fn.contracts.ownership) ++ownership.parameter;
        }

        // Keep ordinary calls named pack or alignas available at file scope.
        parser_task<bool> parser::starts_layout() {
            const auto end = previous_end;
            const auto kind = previous_kind;
            std::vector<token> scanned;
            while (layout_modifier()) {
                scanned.push_back(co_await take());
                if (current.kind != open_parenthesis) break;
                scanned.push_back(co_await take());
                if (current.kind == minus) scanned.push_back(co_await take());
                if (current.kind != close_parenthesis && current.kind != end_of_file) scanned.push_back(co_await take());
                if (current.kind != close_parenthesis) break;
                scanned.push_back(co_await take());
            }
            const bool record = current.kind == struct_keyword ||
                (current.kind == identifier && (current.text(source) == "union" || current.text(source) == "class"));
            lookahead.push_front(current);
            lookahead.insert(lookahead.begin(), scanned.begin() + 1, scanned.end());
            current = scanned.front();
            previous_end = end;
            previous_kind = kind;
            co_return record;
        }

        parse_task parser::parse_native_type(compilation_unit& unit) {
            const auto start = current.offset;
            native_type_declaration decl{};
            if (current.kind == identifier && current.text(source) == "copy") {
                decl.implicit_copy = true;
                co_await take();
            }
            while (layout_modifier()) {
                const bool packing = current.text(source) == "pack";
                const auto diagnostic = packing ? msg::native_packing : msg::native_alignment;
                auto& amount = packing ? decl.packing : decl.alignment;
                if (amount) report(diagnostic);
                co_await take();
                co_await expect(open_parenthesis, msg::expected_parameters);
                const auto bound = co_await parse_bound();
                if (bound.negative || !std::has_single_bit(bound.magnitude) || bound.magnitude > (packing ? 8u : 8192u))
                    report(diagnostic);
                else amount = bound.magnitude;
                co_await expect(close_parenthesis, msg::expected_parameters_end);
            }
            const auto keyword = co_await take();
            const auto name = co_await expect(identifier, msg::expected_native_name);
            decl.name = span_of(name);
            decl.is_class = keyword.text(source) == "class";
            decl.is_union = keyword.text(source) == "union";
            if ((decl.is_union || decl.alignment || decl.packing) && (decl.is_class || current.kind != open_brace))
                report(msg::native_modifier);
            if (current.kind == open_brace || current.kind == less || current.kind == colon) {
                if (current.kind == less) {
                    decl.patterns = co_await parse_patterns(true);
                    active_patterns = decl.patterns;
                }
                auto& fields = decl.fields.emplace();
                const source_span receiver_type{ name.offset, previous_end - name.offset };
                if (current.kind == colon) {
                    do {
                        co_await take();
                        decl.interfaces.push_back(co_await parse_path(msg::expected_native_name));
                    } while (current.kind == comma);
                }
                std::vector<std::pair<node_id, node_id>> calls;
                struct method_info { std::string_view name; bool is_static; };
                std::vector<method_info> methods;
                auto starts_method = [&] {
                    return starts_function(current.kind) || (current.kind == identifier &&
                        (current.text(source) == "view" || current.text(source) == "constant_time"));
                };
                co_await expect(open_brace, msg::expected_block);
                while (current.kind != close_brace && current.kind != end_of_file) {
                    if (starts_method() || (current.kind == mut_keyword && (co_await next_kind()) != var_keyword)) {
                        if (decl.is_union) report(msg::union_fields);
                        sibling_calls = &calls;
                        const auto method = co_await parse_function();
                        sibling_calls = nullptr;
                        auto& fn = std::get<function_declaration>(output.tree.nodes[method.index].value);
                        methods.emplace_back(fn.name.text(source), fn.is_static);
                        fn.owner = decl.name;
                        if (fn.has_receiver()) insert_receiver(fn, receiver_type, decl.is_class);
                        fn.patterns.insert(fn.patterns.begin(), decl.patterns.begin(), decl.patterns.end());
                        active_patterns = decl.patterns;
                        publish_member(unit, method);
                        while (current.kind == semicolon) co_await take();
                        continue;
                    }
                    auto access = field_access::val;
                    if (current.kind == mut_keyword) {
                        if (decl.is_class) report(msg::mut_field);
                        co_await take();
                        if (current.kind != var_keyword) report(msg::mut_field);
                        access = field_access::mut_var;
                    } else if (current.kind == var_keyword) {
                        access = field_access::var;
                    }
                    if (decl.is_union && access != field_access::var) report(msg::union_fields);
                    if (current.kind == var_keyword || current.kind == val_keyword) co_await take();
                    else if (access != field_access::mut_var) report(msg::class_field);
                    const auto field = co_await expect(identifier, msg::expected_variable_name);
                    co_await expect(colon, msg::expected_parameter_colon);
                    const auto type = co_await parse_path(msg::expected_variable_type);
                    if (read_only_pointer(path_name(type.text(source)))) {
                        if (decl.is_union) report(msg::union_fields);
                        access = field_access::val;
                    }
                    fields.push_back({ span_of(field), type, access });
                    if (current.kind == comma) co_await take();
                    else if (current.kind != val_keyword && current.kind != var_keyword && current.kind != mut_keyword &&
                             !starts_method()) break;
                }
                for (const auto& [call, receiver] : calls) {
                    auto& invocation = std::get<call_expression>(output.tree.nodes[call.index].value);
                    const auto method = std::ranges::find(methods, invocation.name.text(source), &method_info::name);
                    if (method == methods.end()) {
                        // A field can hold a callback. Resolve unqualified
                        // calls after local names and imports are known.
                        const auto name = invocation.name.text(source);
                        if (std::ranges::any_of(fields, [&](const auto& field) { return field.name.text(source) == name; })) {
                            output.tree.nodes[receiver.index].value = name_expression{};
                            invocation.implicit_receiver = call_expression::receiver_candidate{ receiver, instruction_kind::none };
                        }
                        continue;
                    }
                    if (method->is_static) {
                        invocation.static_owner = decl.name;
                        continue;
                    }
                    output.tree.nodes[receiver.index].value = name_expression{};
                    invocation.arguments.insert(invocation.arguments.begin(), receiver);
                    invocation.method = true;
                }
                co_await expect(close_brace, msg::expected_block_end);
            }
            active_patterns = {};
            co_return add(start, std::move(decl));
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

        parser_task<template_pattern> parser::parse_pattern() {
            const auto start = current.offset;
            template_pattern pattern{};
            if (current.kind == floating_number || (current.kind == minus && (co_await next_kind()) == floating_number)) {
                const bool negative = current.kind == minus;
                if (negative) co_await take();
                const auto value = co_await take();
                pattern.literal = negative ? -value.floating_value : value.floating_value;
                pattern.spelling = { start, previous_end - start };
            } else if (current.kind == string_literal || current.kind == character_literal) {
                const auto id = co_await parse_primary(line_mode::template_argument);
                const auto& node = output.tree[id];
                pattern.spelling = node.span;
                if (const auto* lit = std::get_if<literal_expression>(&node.value)) {
                    if (auto unit = std::get_if<character_value>(&lit->value)) pattern.literal = *unit;
                    else if (auto bytes = std::get_if<std::string>(&lit->value)) pattern.literal = *bytes;
                    else if (auto span = std::get_if<source_span>(&lit->value)) pattern.literal = std::string(span->text(source));
                }
                output.tree.nodes.pop_back();
            } else if (current.kind == minus || current.kind == number || current.kind == wide_number) {
                pattern.negative = current.kind == minus;
                if (pattern.negative) co_await take();
                const auto kind = current.kind == wide_number ? wide_number : number;
                pattern.integer_literal = span_of(co_await expect(kind, msg::expected_template_parameter));
                pattern.spelling = { start, previous_end - start };
            } else if (current.kind == true_keyword || current.kind == false_keyword) {
                pattern.spelling = span_of(co_await take());
            } else {
                pattern.spelling = co_await parse_path(msg::expected_template_parameter);
                if (current.kind == colon) {
                    co_await take();
                    pattern.value_type = co_await parse_path(msg::expected_parameter_type);
                }
            }
            if (current.kind == ellipsis) {
                pattern.pack = true;
                co_await take();
            }
            co_return pattern;
        }

        parser_task<std::vector<template_pattern>> parser::parse_patterns(bool record) {
            bool has_default = false;
            std::vector<template_pattern> patterns;
            co_await take();
            for (;;) {
                patterns.push_back(co_await parse_pattern());
                if (record && current.kind == equals) {
                    if (patterns.back().pack || patterns.back().value_type) report(msg::expected_template_parameter);
                    co_await take();
                    patterns.back().default_type = co_await parse_path(msg::expected_template_parameter);
                    has_default = true;
                } else if (has_default) report(msg::expected_template_parameter);
                if (current.kind != comma) break;
                if (patterns.back().pack) report(msg::pack_invalid);
                co_await take();
            }
            co_await expect(greater, msg::expected_template_end);
            co_return patterns;
        }

        parser_task<constraint_ptr> parser::parse_constraint(bool list) {
            const auto start = current.offset;
            auto result = std::make_shared<constraint_expression>();
            // A nested probe must not reserve a receiver in the enclosing function.
            auto* calls = std::exchange(sibling_calls, nullptr);
            auto outer = std::exchange(output.tree.nodes, {});
            if (list) {
                co_await take();
                if (current.kind == close_brace) report(msg::expected_expression);
                while (current.kind != close_brace && current.kind != end_of_file) {
                    const auto pos = current.offset;
                    const auto expr = co_await parse_expression();
                    std::optional<source_span> type;
                    if (current.kind == colon) {
                        co_await take();
                        type = co_await parse_path(msg::expected_result_type);
                    }
                    result->requirements.push_back({ expr, type });
                    if (current.kind == semicolon) co_await take();
                    else if (current.kind != close_brace && (!line_break_before_current() || pos == current.offset)) break;
                }
                co_await expect(close_brace, msg::expected_block_end);
            } else {
                const auto previous = std::exchange(in_constraint, true);
                co_await parse_expression(fallback_precedence);
                in_constraint = previous;
            }
            result->nodes = std::exchange(output.tree.nodes, std::move(outer));
            result->span = { start, previous_end - start };
            sibling_calls = calls;
            co_return result;
        }

        parse_task parser::parse_concept() {
            co_await take();
            concept_declaration decl{ span_of(co_await expect(identifier, msg::expected_function_name)) };
            if (current.kind == less) decl.patterns = co_await parse_patterns();
            else report(msg::expected_template_parameter);
            active_patterns = decl.patterns;
            if (current.kind == open_parenthesis) {
                co_await take();
                while (current.kind == identifier) {
                    const auto name = span_of(co_await take());
                    co_await expect(colon, msg::expected_parameter_type);
                    const auto type = co_await parse_path(msg::expected_parameter_type);
                    decl.parameters.push_back({ name, type });
                    if (current.kind != comma) break;
                    co_await take();
                }
                co_await expect(close_parenthesis, msg::expected_parameters);
            }
            if (current.kind == open_brace) decl.condition = co_await parse_constraint(true);
            else {
                co_await expect(equals, msg::expected_expression);
                decl.condition = co_await parse_constraint(false);
            }
            active_patterns = {};
            output.tree.concepts.push_back(std::move(decl));
            co_return node_id{};
        }

        parse_task parser::parse_interface(compilation_unit& unit, bool structural) {
            co_await take();
            interface_declaration decl{ span_of(co_await expect(identifier, msg::expected_native_name)), structural };
            if (current.kind == less) decl.patterns = co_await parse_patterns();
            const template_pattern self{ decl.name };
            co_await expect(open_brace, msg::expected_block);
            std::vector<std::pair<node_id, node_id>> calls;
            std::vector<std::string_view> names;
            while (current.kind != close_brace && current.kind != end_of_file) {
                if (current.kind == semicolon) {
                    co_await take();
                    continue;
                }
                if (current.kind == identifier && current.text(source) == "type") {
                    co_await take();
                    const auto name = span_of(co_await expect(identifier, msg::expected_native_name));
                    co_await expect(colon, msg::expected_parameter_colon);
                    const auto bound = co_await parse_path(msg::expected_parameter_type);
                    decl.associated.push_back({ name, bound });
                    continue;
                }
                const auto begin = current.offset;
                active_patterns = decl.patterns.empty() ? std::span(&self, 1) : std::span<const template_pattern>(decl.patterns);
                sibling_calls = &calls;
                const auto method = co_await parse_function(std::nullopt, true);
                sibling_calls = nullptr;
                auto* fn = std::get_if<function_declaration>(&output.tree.nodes[method.index].value);
                if (!fn || current.offset == begin) {
                    report(msg::expected_modified_function);
                    if (current.offset == begin) co_await take();
                    continue;
                }
                names.push_back(fn->name.text(source));
                if (!fn->body()) {
                    decl.requirements.push_back(std::move(*fn));
                    output.tree.nodes.pop_back();
                    continue;
                }
                fn->owner = decl.name;
                fn->interface_default = true;
                // The implicit receiver makes even a parameterless default a template.
                fn->patterns.insert(fn->patterns.begin(), self);
                insert_receiver(*fn, decl.name, true);
                decl.defaults.push_back(method);
                publish_member(unit, method);
            }
            for (const auto& [call, receiver] : calls) {
                auto& invocation = std::get<call_expression>(output.tree.nodes[call.index].value);
                if (!std::ranges::contains(names, invocation.name.text(source))) continue;
                output.tree.nodes[receiver.index].value = name_expression{};
                invocation.arguments.insert(invocation.arguments.begin(), receiver);
                invocation.method = true;
            }
            co_await expect(close_brace, msg::expected_block_end);
            active_patterns = {};
            output.tree.interfaces.push_back(std::move(decl));
            co_return node_id{};
        }

        parse_task parser::parse_function(std::optional<external_declaration> external, bool interface_member) {
            const auto start = current.offset;
            function_contracts contracts;
            if (!external && !sibling_calls && current.kind == identifier && current.text(source) != "constant_time" && current.text(source) != "naked") {
                contracts.file_private = current.text(source) == "private";
                co_await take();
            }
            bool pure = false;
            bool is_static = false;
            auto access = borrow_kind::none;
            bool nonthrowing = false;
            bool unsafe_call = false;
            bool naked = false;
            auto inlining = inline_policy::none;
            auto evaluation = evaluation_policy::ordinary;
            while (current.kind != function_keyword) {
                if (sibling_calls && (current.kind == mut_keyword || (current.kind == identifier && current.text(source) == "view"))) {
                    if (access != borrow_kind::none || is_static) report(msg::invalid_function_modifier);
                    else access = current.kind == mut_keyword ? borrow_kind::mut : borrow_kind::view;
                    co_await take();
                    continue;
                }
                if (current.kind == identifier && current.text(source) == "naked") {
                    if (naked || external || sibling_calls) report(msg::invalid_function_modifier);
                    naked = true;
                    co_await take();
                    continue;
                }
                if (!starts_function(current.kind) && !(current.kind == identifier && current.text(source) == "constant_time")) break;
                if (current.kind == constexpr_keyword || current.kind == consteval_keyword) {
                    if (evaluation != evaluation_policy::ordinary || external) report(msg::invalid_function_modifier);
                    evaluation = current.kind == constexpr_keyword ? evaluation_policy::constant_capable : evaluation_policy::immediate;
                    const auto modifier = co_await take();
                    if (!external && !sibling_calls && modifier.offset == start && evaluation == evaluation_policy::constant_capable &&
                        (current.kind == val_keyword || current.kind == var_keyword || current.kind == open_brace)) {
                        co_return co_await parse_constant_statement(start, line_mode::statement);
                    }
                    continue;
                }
                if (current.kind == unsafe_keyword) {
                    if (unsafe_call) report(msg::invalid_function_modifier);
                    unsafe_call = true;
                    const auto modifier = co_await take();
                    if (!external && !sibling_calls && modifier.offset == start && current.kind == open_brace) {
                        ++unsafe_depth;
                        const auto block = co_await parse_block();
                        --unsafe_depth;
                        co_return block;
                    }
                    continue;
                }
                auto modifier = [&](bool& flag, bool allow_external = false) {
                    if (flag || (external && !allow_external)) report(msg::invalid_function_modifier);
                    flag = true;
                };
                if (current.kind == static_keyword) {
                    if (!sibling_calls || access != borrow_kind::none) report(msg::invalid_function_modifier);
                    else modifier(is_static);
                } else if (current.kind == identifier) modifier(contracts.constant_time);
                else if (current.kind == isolated_keyword) modifier(contracts.isolated);
                else if (current.kind == noalloc_keyword) modifier(contracts.noalloc);
                else if (current.kind == noreturn_keyword) modifier(contracts.noreturn);
                else if (current.kind == nodiscard_keyword) modifier(contracts.nodiscard, true);
                else if (current.kind == noexcept_keyword) {
                    if (nonthrowing) report(msg::invalid_function_modifier);
                    nonthrowing = true;
                } else if (current.kind == pure_keyword) {
                    if (pure || external) report(msg::invalid_function_modifier);
                    pure = true;
                } else {
                    if (inlining != inline_policy::none) report(msg::invalid_function_modifier);
                    inlining = current.kind == inline_keyword ? inline_policy::preferred : inline_policy::required;
                    if (external && inlining == inline_policy::required) report(msg::forceinline_body);
                }
                co_await take();
            }
            if (contracts.constant_time && (inlining != inline_policy::none || evaluation != evaluation_policy::ordinary || unsafe_call))
                report(msg::invalid_function_modifier);
            co_await expect(function_keyword, msg::expected_modified_function);
            auto name = co_await expect(identifier, msg::expected_function_name);
            source_span receiver{};
            const auto first = name.offset;
            std::vector<template_pattern> patterns;
            for (;;) {
                if (current.kind == less) {
                    if (external) report(msg::invalid_function_modifier);
                    patterns = co_await parse_patterns();
                }
                if (current.kind != dot) break;
                if (external || sibling_calls) report(msg::invalid_function_modifier);
                receiver = { first, previous_end - first };
                patterns.clear();
                co_await take();
                name = co_await expect(identifier, msg::expected_function_name);
            }
            if (!patterns.empty()) active_patterns = patterns;
            co_await expect(open_parenthesis, msg::expected_parameters);

            std::vector<parameter> parameters;
            if (receiver.length) parameters.push_back({ { name.offset, 0 }, receiver });
            while (current.kind != close_parenthesis && current.kind != end_of_file) {
                if (external && current.kind == ellipsis) {
                    if (parameters.empty() || external->dynamic() || std::ranges::any_of(parameters, [](const auto& p) { return p.default_value.has_value(); }))
                        report(msg::ffi_variadic);
                    external->c_variadic = true;
                    co_await take();
                    break;
                }
                const bool block = current.kind == inline_keyword && interface_member;
                if (block) co_await take();
                const bool required = current.kind == constexpr_keyword;
                if (required) {
                    if (external) report(msg::invalid_function_modifier);
                    co_await take();
                }
                const auto parameter_name = co_await expect(identifier, msg::expected_parameter_name);
                if (!external && !interface_member && parameter_name.length && (current.kind == comma || current.kind == close_parenthesis)) {
                    const source_span inferred{ parameter_name.offset, 0 };
                    template_pattern pattern{ inferred, {}, {} };
                    pattern.implicit = true;
                    // A declared pack stays last. The new slots follow all
                    // explicitly named, non-pack template parameters.
                    if (!patterns.empty() && patterns.back().pack) patterns.insert(patterns.end() - 1, pattern);
                    else patterns.push_back(pattern);
                    active_patterns = patterns;
                    parameters.push_back({ span_of(parameter_name), inferred, required });
                    parameters.back().inferred_type = true;
                    if (current.kind != comma) break;
                    co_await take();
                    continue;
                }
                co_await expect(colon, msg::expected_parameter_colon);
                auto borrow = borrow_kind::none;
                const auto type_start = current.offset;
                if (current.kind == mut_keyword || (current.kind == identifier && current.text(source) == "view")) {
                    borrow = current.kind == mut_keyword ? borrow_kind::mut : borrow_kind::view;
                    co_await take();
                }
                // A leading view on a pointer belongs to its pointee. Parentheses
                // make the pointer itself the subject of a call-scoped borrow.
                const bool grouped = borrow == borrow_kind::view && current.kind == open_parenthesis;
                source_span type;
                if (grouped) type = co_await parse_function_type(true);
                else type = co_await parse_path(msg::expected_parameter_type);
                if (!grouped && borrow == borrow_kind::view && pointer_spelling(path_name(type.text(source)))) {
                    type = { type_start, type.offset + type.length - type_start };
                    borrow = borrow_kind::none;
                }
                const bool pack = current.kind == ellipsis;
                if (pack) {
                    if (patterns.empty() || !patterns.back().pack || required) report(msg::pack_invalid);
                    co_await take();
                    if (current.kind == comma && (co_await next_kind()) != close_parenthesis) report(msg::pack_invalid);
                }
                const bool view_pack = pack && borrow == borrow_kind::view;
                parameters.push_back({ span_of(parameter_name), type, required, {}, false,
                                       view_pack ? borrow_kind::none : borrow, pack, view_pack });
                parameters.back().inline_block = block;
                if (current.kind == equals) {
                    if (pack || borrow != borrow_kind::none) report(msg::invalid_default_parameter);
                    co_await take();
                    const auto first = output.tree.nodes.size();
                    const auto value = co_await parse_expression(assignment, line_mode::parenthesized);
                    auto& param = parameters.back();
                    param.default_value = value;
                    param.default_nodes = value.index + 1 - first;
                    if (std::holds_alternative<name_expression>(output.tree[value].value)) {
                        const auto name = output.tree[value].span.text(source);
                        for (std::size_t i = 0; i + 1 < parameters.size(); ++i) {
                            if (parameters[i].name.text(source) == name) param.default_from = i;
                        }
                    }
                }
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
            constraint_ptr constraint;
            if (current.kind == identifier && current.text(source) == "where") {
                if (patterns.empty()) report(msg::constraint_template);
                co_await take();
                constraint = co_await parse_constraint(false);
            }
            if (current.kind == identifier && current.text(source) == "batch_for") {
                if (!contracts.file_private || !unsafe_call || !nonthrowing || external || !patterns.empty() ||
                    receiver.length || evaluation != evaluation_policy::ordinary || parameters.size() != 3)
                    report(msg::invalid_function_modifier);
                co_await take();
                co_await expect(open_parenthesis, msg::expected_parameters);
                const auto operation = co_await parse_path(msg::expected_function_name, false);
                co_await expect(comma, msg::expected_parameter_type);
                const auto factory = co_await parse_path(msg::expected_function_name, false);
                co_await expect(close_parenthesis, msg::expected_parameters_end);
                contracts.batch = batch_specialization{ operation, factory };
            }
            for (;;) {
                // An unsafe modifier can also start the next declaration in an extern block.
                const bool safety = current.kind == unsafe_keyword && (co_await next_kind()) == identifier &&
                    !lookahead.empty() && lookahead.front().text(source) == "requires";
                if (safety) {
                    if (!unsafe_call) report(msg::safety_function);
                    co_await take();
                }
                if (current.kind != identifier || (current.text(source) != "requires" && current.text(source) != "ensures")) break;
                const bool post = current.text(source) == "ensures";
                if (external && post) report(msg::invalid_resource_contract);
                co_await take();
                if (!post && !safety && contracts.accepts_all) report(msg::requires_all);
                if (!post && !safety && current.kind == true_keyword) {
                    if (contracts.constrains_inputs()) report(msg::requires_all);
                    contracts.accepts_all = true;
                    co_await take();
                    continue;
                }
                for (;;) {
                    const auto begin = current.offset;
                    const bool release = post && current.kind == bang;
                    if (release) co_await take();
                    const auto predicate = current.text(source);
                    if (current.kind == identifier && (predicate == "__exclusive" || predicate == "__readable" ||
                        predicate == "__writable" || predicate == "__aligned" || predicate == "disjoint") &&
                        (co_await next_kind()) == open_parenthesis) {
                        co_await take();
                        co_await take();
                        const auto operand = co_await parse_operand(parameters, false);
                        const auto* parameter = std::get_if<std::size_t>(&operand);
                        if (!parameter) report(msg::invalid_resource_contract);
                        if (predicate == "__exclusive") {
                            co_await expect(close_parenthesis, msg::expected_arguments_end);
                            const auto effect = post ? (release ? ownership_effect::release : ownership_effect::acquire) :
                                (safety ? ownership_effect::unsafe_require : ownership_effect::require);
                            if (parameter) contracts.ownership.push_back({ *parameter, effect, { begin, previous_end - begin } });
                        } else {
                            const auto access = predicate == "__readable" ? instruction_kind::readable :
                                predicate == "__writable" ? instruction_kind::writable :
                                predicate == "__aligned" ? instruction_kind::aligned : instruction_kind::none;
                            if (!safety || (!memory_predicate(access) && predicate != "disjoint")) report(msg::invalid_resource_contract);
                            std::optional<std::size_t> other;
                            if (predicate == "disjoint") {
                                co_await expect(comma, msg::invalid_resource_contract);
                                const auto second = co_await parse_operand(parameters, false);
                                if (const auto* i = std::get_if<std::size_t>(&second)) other = *i;
                                else report(msg::invalid_resource_contract);
                            }
                            co_await expect(comma, msg::invalid_resource_contract);
                            const auto size = co_await parse_operand(parameters, false);
                            co_await expect(close_parenthesis, msg::expected_arguments_end);
                            if (parameter) {
                                if (const auto* i = std::get_if<std::size_t>(&size)) contracts.memory.push_back({ *parameter, access, *i, other });
                                else if (const auto* n = std::get_if<decimal_bound>(&size)) contracts.memory.push_back({ *parameter, access, *n, other });
                                else report(msg::invalid_resource_contract);
                            }
                        }
                        if (current.kind != double_ampersand) break;
                        co_await take();
                        continue;
                    }
                    if (release) report(msg::invalid_resource_contract);
                    std::optional<contract_guard> guard;
                    if (!post && (current.kind == bang || (current.kind == identifier && (co_await next_kind()) == double_pipe))) {
                        const bool positive = current.kind == bang;
                        if (positive) co_await take();
                        const auto flag = co_await parse_operand(parameters, false);
                        if (const auto* index = std::get_if<std::size_t>(&flag)) guard = contract_guard{ *index, positive };
                        else report(msg::contract_guard);
                        co_await expect(double_pipe, msg::contract_guard);
                    }
                    auto left = co_await parse_operand(parameters, post);
                    const auto op = current.kind;
                    if (op != less && op != less_equals && op != greater && op != greater_equals &&
                        op != double_equals && op != bang_equals) {
                        report(msg::contract_comparison);
                        break;
                    }
                    co_await take();
                    auto right = co_await parse_operand(parameters, post);
                    contracts.conditions.push_back({ post, left, op, right, { begin, previous_end - begin }, guard, false, safety });
                    if (current.kind != double_ampersand) break;
                    co_await take();
                }
            }
            if (interface_member && current.kind != open_brace && current.kind != equals) {
                active_patterns = {};
                co_return add(start, function_declaration{ span_of(name), std::move(parameters), return_type,
                    external_declaration{ {}, external_abi::invalid }, pure, inlining, evaluation, {}, false,
                    unsafe_call, nonthrowing, std::move(patterns), {}, std::move(contracts), {}, access, false, is_static });
            }
            if (external && current.kind == else_keyword) {
                if (!external->dynamic() || external->optional()) report(msg::invalid_import_fallback);
                const auto fallback = co_await take();
                if (current.kind == open_brace) {
                    external->fallback = co_await parse_block();
                } else {
                    // Lower a named fallback into an ordinary call on the already
                    // bound parameters. Its effects and exceptions follow the body.
                    const auto target = co_await parse_path(msg::expected_function_name, false);
                    call_expression call{ target, {} };
                    call.forward_import = true;
                    for (const auto& param : parameters) {
                        const auto arg = add(param.name.offset, name_expression{});
                        output.tree.nodes[arg.index].span = param.name;
                        call.arguments.push_back(arg);
                    }
                    const auto invoke = add(target.offset, std::move(call));
                    external->forwarded_call = invoke;
                    const bool returns_value = return_type && return_type->text(source) != "void";
                    const auto statement = returns_value ? add(target.offset, return_statement{ invoke })
                        : add(target.offset, expression_statement{ invoke });
                    block_statement block;
                    block.statements.push_back(statement);
                    external->fallback = add(fallback.offset, std::move(block));
                }
            }
            if (external && current.kind != open_brace && current.kind != equals) {
                active_patterns = {};
                co_return add(start, function_declaration{ span_of(name), std::move(parameters), return_type, *external, false, inlining, evaluation, {}, false, unsafe_call, nonthrowing, {}, {}, std::move(contracts) });
            }
            if (external) report(msg::external_body);
            std::vector<std::pair<node_id, node_id>> implicit_calls;
            auto* enclosing_calls = sibling_calls;
            if (receiver.length) sibling_calls = &implicit_calls;
            if (!parameters.empty() && parameters.back().pack)
                active_parameter_pack = parameters.back().name.text(source);
            node_id body;
            const bool expression_body = current.kind == equals;
            const auto prior_returns = value_returns;
            if (expression_body) {
                const auto marker = co_await take();
                const auto result = co_await parse_return_value(marker.offset);
                body = add(marker.offset, block_statement{ { result } });
            } else {
                const auto start_locals = local_names.size();
                if (!instruction_sets.empty()) {
                    for (const auto& parameter : parameters) local_names.push_back(parameter.name.text(source));
                }
                body = co_await parse_block();
                local_names.resize(start_locals);
            }
            active_parameter_pack = {};
            sibling_calls = enclosing_calls;
            for (const auto& [call, argument] : implicit_calls) {
                auto& invocation = std::get<call_expression>(output.tree.nodes[call.index].value);
                output.tree.nodes[argument.index].value = name_expression{};
                invocation.implicit_receiver = call_expression::receiver_candidate{ argument, text_method(invocation.name.text(source)) };
            }
            active_patterns = {};
            // Count only function returns. Lambdas also have a synthetic
            // return node in this range but bind their results separately.
            const bool deduce_result = !return_type && !interface_member && value_returns != prior_returns;
            co_return add(start, function_declaration{ span_of(name), std::move(parameters), return_type, body, pure, inlining, evaluation, {}, false, unsafe_call, nonthrowing, std::move(patterns), {}, std::move(contracts), receiver, access, receiver.length != 0, is_static, std::move(constraint), false, false, naked, deduce_result, expression_body });
        }

        parse_task parser::parse_constant_statement(std::size_t start, line_mode mode) {
            if (current.kind == open_brace) {
                ++constant_blocks;
                const auto id = co_await parse_block();
                --constant_blocks;
                auto& node = output.tree.nodes[id.index];
                std::get<block_statement>(node.value).requires_constant = true;
                node.span = { start, previous_end - start };
                co_return id;
            }
            if (current.kind != val_keyword) report(msg::expected_constant_statement);
            if (current.kind != val_keyword && current.kind != var_keyword) co_return add(start, block_statement{});
            const auto id = co_await parse_variable(mode);
            auto& node = output.tree.nodes[id.index];
            std::get<variable_declaration>(node.value).requires_constant = true;
            node.span = { start, previous_end - start };
            co_return id;
        }

        parse_task parser::parse_variable(line_mode mode) {
            const auto keyword = co_await take();
            const bool alias = keyword.kind == val_keyword && current.kind == ampersand;
            if (alias) co_await take();
            const auto name = co_await expect(identifier, msg::expected_variable_name);
            std::optional<source_span> type;
            if (current.kind == colon) {
                co_await take();
                type = co_await parse_path(msg::expected_variable_type);
            }

            co_await expect(equals, msg::expected_initializer);
            const auto initializer = co_await parse_expression(assignment, mode);
            if (!instruction_sets.empty()) local_names.push_back(name.text(source));
            variable_declaration variable{ keyword.kind, span_of(name), type, initializer };
            variable.explicit_alias = alias;
            co_return add(keyword.offset, variable);
        }

        parse_task parser::parse_statement(line_mode mode, bool in_block) {
            switch (current.kind) {
                case constexpr_keyword: return parse_local_constant(mode);
                case unsafe_keyword: return parse_unsafe_block();
                case open_brace: return parse_block();
                case val_keyword:
                case var_keyword: return parse_variable(mode);

                case if_keyword: return parse_if();
                case while_keyword: return parse_while();
                case do_keyword: return parse_do_while();
                case for_keyword: return parse_for();

                case break_keyword:
                case continue_keyword: return parse_loop_jump();
                case return_keyword: return parse_return();
                case throw_keyword: return parse_throw();
                case try_keyword: return parse_try(mode, true);
                default: return parse_expression_statement(mode, in_block);
            }
        }

        parse_task parser::parse_control_body() {
            if (current.kind == semicolon) {
                const auto empty = co_await take();
                co_return add(empty.offset, block_statement{});
            }
            const auto start_locals = local_names.size();
            const auto body = co_await parse_statement();
            local_names.resize(start_locals);
            co_return body;
        }

        parse_task parser::parse_unsafe_block() {
            co_await take();
            ++unsafe_depth;
            const auto block = co_await parse_block();
            --unsafe_depth;
            co_return block;
        }

        parse_task parser::parse_block() {
            const auto opening = co_await expect(open_brace, msg::expected_block);
            co_return co_await parse_block_contents(opening.offset);
        }

        parse_task parser::parse_block_contents(std::size_t opening, bool closure) {
            const auto start_locals = local_names.size();
            block_statement block;
            // A new function is a recovery point for a missing closing brace.
            while (current.kind != close_brace && current.kind != end_of_file &&
                   (!starts_function(current.kind) || current.kind == constexpr_keyword || current.kind == unsafe_keyword || current.kind == noexcept_keyword) && current.kind != extern_keyword) {
                if (current.kind == semicolon) {
                    co_await take();
                    continue;
                }
                const auto start = current.offset;
                // Preserve expression forms in result position, including nested closures.
                if (closure && current.kind == open_brace) {
                    co_await take();
                    if (co_await starts_lambda()) {
                        const auto value = co_await parse_lambda(start);
                        block.statements.push_back(add(start, expression_statement{ value }));
                    } else {
                        const auto scope = co_await parse_block_contents(start);
                        block.statements.push_back(scope);
                    }
                } else if (closure && (current.kind == try_keyword || (current.kind == identifier && current.text(source) == "match"))) {
                    const auto value = co_await parse_expression();
                    block.statements.push_back(add(start, expression_statement{ value }));
                } else {
                    const auto statement = co_await parse_statement(line_mode::statement, true);
                    block.statements.push_back(statement);
                }
                if (current.offset == start) {
                    co_await take();
                    continue;
                }
                require_separator();
            }
            co_await expect(close_brace, msg::expected_block_end);
            local_names.resize(start_locals);
            co_return add(opening, std::move(block));
        }

        parse_task parser::parse_if() {
            const auto keyword = co_await take();
            std::optional<node_id> constant_begin;
            if (current.kind == constexpr_keyword) {
                if (active_patterns.empty()) report(msg::template_condition_scope);
                else constant_begin = node_id{ output.tree.nodes.size() };
                co_await take();
            }
            const auto condition = co_await parse_expression();
            const auto then_branch = co_await parse_control_body();
            if (previous_kind != semicolon && current.kind == semicolon) co_await take();
            std::optional<node_id> else_branch;
            // An unbraced if can end immediately before a match's 'else ->'.
            if (current.kind == else_keyword && !((co_await next_kind()) == minus && !lookahead.empty() &&
                source.substr(lookahead.front().offset).starts_with("->"))) {
                co_await take();
                else_branch = co_await parse_control_body();
            }
            co_return add(keyword.offset, if_statement{ condition, then_branch, else_branch, constant_begin });
        }

        // Keep ordinary calls to a function named match. A selection must
        // have a block, with or without a parenthesized subject.
        parser_task<bool> parser::starts_match() {
            if (current.kind != identifier || current.text(source) != "match" || machine_body || !machine_tokens.empty())
                co_return false;
            const auto next = co_await next_kind();
            if (next == open_brace) co_return true;
            if (next != open_parenthesis) co_return false;
            const auto end = previous_end;
            const auto kind = previous_kind;
            std::vector<token> scanned;
            scanned.push_back(co_await take());
            unsigned depth = 0;
            do {
                if (current.kind == open_parenthesis) ++depth;
                if (current.kind == close_parenthesis) --depth;
                scanned.push_back(co_await take());
            } while (depth && current.kind != end_of_file);
            // A call followed by an independent block on the next line
            // remains two statements.
            const bool selection = current.kind == open_brace && !line_break_before_current();
            lookahead.push_front(current);
            lookahead.insert(lookahead.begin(), scanned.begin() + 1, scanned.end());
            current = scanned.front();
            previous_end = end;
            previous_kind = kind;
            co_return selection;
        }

        node_id parser::implicit_reference(source_span subject) {
            const auto reference = add(subject.offset, name_expression{});
            output.tree.nodes[reference.index].span = subject;
            return reference;
        }

        parse_task parser::parse_match_test(source_span subject) {
            if (!subject.length) co_return co_await parse_expression(assignment, line_mode::match_label);
            const auto reference = implicit_reference(subject);
            const auto label = co_await parse_expression(assignment, line_mode::match_label);
            const auto site = output.tree[label].span;
            if (current.kind != range_closed && current.kind != range_until)
                co_return add(site.offset, binary_expression{ reference, double_equals, label, site });

            const auto delimiter = co_await take();
            const auto lower = add(site.offset, binary_expression{ reference, greater_equals, label, site });
            const auto second = implicit_reference(subject);
            const auto end = co_await parse_expression(assignment, line_mode::match_label);
            const auto upper = add(output.tree[end].span.offset, binary_expression{
                second, delimiter.kind == range_closed ? less_equals : less, end, output.tree[end].span });
            co_return add(site.offset, binary_expression{ lower, double_ampersand, upper, span_of(delimiter) });
        }

        parser_task<std::vector<node_id>> parser::parse_match_fields(source_span subject) {
            co_await take();
            co_await expect(open_brace, msg::expected_block);
            std::vector<node_id> fields;
            std::unordered_map<std::string_view, source_span> seen;
            do {
                const auto field = co_await expect(identifier, msg::expected_member);
                if (!field.length) break;
                if (!seen.emplace(field.text(source), span_of(field)).second)
                    output.syntax_diagnostics.push_back({ span_of(field), output.language(msg::match_field_duplicate) });
                const auto value = add(field.offset, unary_expression{ dot, implicit_reference(subject), span_of(field) });
                auto name = field;
                if (current.kind == colon) {
                    co_await take();
                    name = co_await expect(identifier, msg::expected_variable_name);
                }
                fields.push_back(add(field.offset, variable_declaration{ val_keyword, span_of(name), {}, value }));
                if (!instruction_sets.empty()) local_names.push_back(name.text(source));
                if (current.kind != comma) break;
                co_await take();
            } while (current.kind != close_brace);
            co_await expect(close_brace, msg::expected_block_end);
            co_return fields;
        }

        parse_task parser::parse_match(match_form form) {
            const auto keyword = co_await take();
            match_statement selection{ form, {}, {}, {} };
            source_span subject{};
            if (current.kind == open_parenthesis) {
                // '(' cannot name a source variable. The private val saves a
                // single evaluation even across nested matches and guards.
                subject = span_of(co_await take());
                const auto input = co_await parse_expression(assignment, line_mode::parenthesized);
                co_await expect(close_parenthesis, msg::expected_expression_end);
                selection.subject = add(keyword.offset, variable_declaration{ val_keyword, subject, {}, input });
            }
            co_await expect(open_brace, msg::expected_block);
            while (current.kind != close_brace && current.kind != end_of_file) {
                if (current.kind == semicolon) {
                    co_await take();
                    continue;
                }
                if (selection.has_total_arm()) report(msg::match_else_last);
                const auto start = current.offset;
                const auto locals = local_names.size();
                const bool fallback = current.kind == else_keyword;
                match_arm arm{};
                if (fallback) {
                    co_await take();
                } else {
                    if (current.kind == val_keyword) {
                        if (!selection.subject) {
                            report(msg::match_field_subject);
                            break;
                        }
                        arm.bindings = co_await parse_match_fields(subject);
                    } else {
                        arm.tests.push_back(co_await parse_match_test(subject));
                        while (current.kind == comma) {
                            co_await take();
                            arm.tests.push_back(co_await parse_match_test(subject));
                        }
                    }
                    if (current.kind == if_keyword) {
                        co_await take();
                        arm.guard = co_await parse_expression(assignment, line_mode::match_label);
                    }
                }
                const auto dash = co_await expect(minus, msg::match_arrow);
                const auto tip = co_await expect(greater, msg::match_arrow);
                if (tip.length && tip.offset != dash.offset + dash.length) report(msg::match_arrow);
                if (form == match_form::statement) arm.body = co_await parse_control_body();
                else arm.body = co_await parse_expression();
                local_names.resize(locals);
                if (fallback) selection.fallback = arm.body;
                else selection.arms.push_back(std::move(arm));
                if (current.offset == start) break;
                require_separator();
            }
            if (selection.arms.empty() && !selection.fallback) report(msg::match_empty);
            co_await expect(close_brace, msg::expected_block_end);
            co_return add(keyword.offset, std::move(selection));
        }

        parse_task parser::parse_while() {
            const auto keyword = co_await take();
            const auto condition = co_await parse_expression();
            const auto body = co_await parse_control_body();
            co_return add(keyword.offset, while_statement{ condition, body });
        }

        parse_task parser::parse_do_while() {
            const auto keyword = co_await take();
            const auto start_locals = local_names.size();
            const auto body = co_await parse_statement();
            local_names.resize(start_locals);
            co_await expect(while_keyword, msg::expected_while);
            const auto condition = co_await parse_expression();
            co_return add(keyword.offset, do_while_statement{ body, condition });
        }

        parser::token_read parser::for_separator(message_id<0> message) {
            // Recover at a misplaced colon without losing the rest of the header.
            if (current.kind != colon) return expect(semicolon, message);
            report(message);
            return take();
        }

        parse_task parser::parse_for() {
            const auto keyword = co_await take();
            const auto start_locals = local_names.size();
            co_await expect(open_parenthesis, msg::expected_for_header);
            if (current.kind == identifier && (co_await next_kind()) == identifier &&
                (machine_tokens.empty() ? lookahead.front() : machine_tokens.front()).text(source) == "in") {
                const auto element = co_await take();
                co_await take();
                co_return co_await parse_iteration(span_of(keyword), span_of(element));
            }

            const auto initializer = co_await parse_statement(line_mode::parenthesized);
            co_await for_separator(msg::expected_for_condition);
            const auto condition = co_await parse_expression(assignment, line_mode::parenthesized);
            co_await for_separator(msg::expected_for_update);
            const bool discard_update = current.kind == discard_keyword;
            if (discard_update) co_await take();
            const auto update = co_await parse_expression(assignment, line_mode::parenthesized);
            co_await expect(close_parenthesis, msg::expected_for_end);
            const auto body = co_await parse_control_body();
            local_names.resize(start_locals);
            co_return add(keyword.offset, for_statement{ initializer, condition, update, body, discard_update });
        }

        parse_task parser::parse_iteration_body(source_span element) {
            co_await expect(close_parenthesis, msg::expected_for_end);
            const auto start_locals = local_names.size();
            if (!instruction_sets.empty()) local_names.push_back(element.text(source));
            const auto body = co_await parse_control_body();
            local_names.resize(start_locals);
            co_return body;
        }

        parse_task parser::parse_iteration(source_span keyword, source_span element) {
            if (current.kind == identifier && !active_patterns.empty() && active_patterns.back().pack &&
                (current.text(source) == active_patterns.back().spelling.text(source) || current.text(source) == active_parameter_pack) &&
                (co_await next_kind()) == close_parenthesis) {
                const auto pack = co_await take();
                const auto body = co_await parse_iteration_body(element);
                co_return add(keyword.offset, pack_iteration{ element, span_of(pack), body });
            }
            const auto input = co_await parse_expression(assignment, line_mode::parenthesized);
            if (current.kind == range_until || current.kind == range_closed)
                co_return co_await parse_range_iteration(keyword, element, input);

            // The cursor lives in its own block so nested traversals can
            // use the same private binding site.
            auto invoke = [&](node_id receiver, std::string_view member) {
                call_expression call{ keyword, { receiver }, instruction_kind::none, 0, {}, true };
                call.protocol_member = member;
                return add(keyword.offset, std::move(call));
            };
            const auto start = invoke(input, "iterator");
            const auto local = add(keyword.offset, variable_declaration{ var_keyword, keyword, {}, start });
            const auto condition = invoke(implicit_reference(keyword), "has_next");
            const auto next = invoke(implicit_reference(keyword), "next");
            const auto item = add(element.offset, variable_declaration{ val_keyword, element, {}, next });
            const auto body = co_await parse_iteration_body(element);
            const auto visit = add(keyword.offset, block_statement{ { item, body } });
            const auto loop = add(keyword.offset, while_statement{ condition, visit });
            co_return add(keyword.offset, block_statement{ { local, loop } });
        }

        parse_task parser::parse_range_iteration(source_span keyword, source_span element, node_id first) {
            const auto counter = add(keyword.offset, variable_declaration{ var_keyword, keyword, {}, first });
            const auto delimiter = co_await take();
            const auto site = span_of(delimiter);
            const auto end = co_await parse_expression(assignment, line_mode::parenthesized);
            const auto limit = add(site.offset, variable_declaration{ val_keyword, site, {}, end });
            const auto initializer = add(keyword.offset, range_initializer{ counter, limit });

            // A synthetic test has no source span to flag as an always-true condition.
            auto compare = [&](token_kind op) {
                return add(previous_end, binary_expression{ implicit_reference(keyword), op, implicit_reference(site), site });
            };
            const bool closed = delimiter.kind == range_closed;
            const auto condition = compare(closed ? less_equals : less);
            std::optional<node_id> last;
            if (closed) last = compare(double_equals);
            const auto target = implicit_reference(keyword);
            const auto one = add(previous_end, literal_expression{ std::uint64_t{1} });
            const auto update = add(site.offset, assignment_expression{ target, plus_equals, one, site });

            // The body sees only a fresh read-only copy of the counter.
            const auto item = add(element.offset, variable_declaration{ val_keyword, element, {}, implicit_reference(keyword) });
            const auto body = co_await parse_iteration_body(element);
            const auto visit = add(element.offset, block_statement{ { item, body } });
            co_return add(keyword.offset, for_statement{ initializer, condition, update, visit, false, last });
        }

        parse_task parser::parse_loop_jump() {
            const auto keyword = co_await take();
            if (keyword.kind == break_keyword) {
                co_return add(keyword.offset, break_statement{});
            }
            co_return add(keyword.offset, continue_statement{});
        }

        parse_task parser::parse_return() {
            if (constant_blocks) report(msg::constant_escape);
            const auto keyword = co_await take();
            const bool ends_statement = current.kind == end_of_file || current.kind == close_brace || current.kind == semicolon;
            if (ends_statement || line_break_before_current()) co_return add(keyword.offset, return_statement{});
            co_return co_await parse_return_value(keyword.offset);
        }

        parse_task parser::parse_return_value(std::size_t start) {
            ++value_returns;
            const auto expression = co_await parse_expression();
            auto& nodes = output.tree.nodes;
            if (std::holds_alternative<match_statement>(nodes[expression.index].value)) {
                // A direct return can use the ordinary CFG and the declared
                // return type on every edge. Rebuild the root in postorder.
                auto selection = std::get<match_statement>(std::move(nodes.back().value));
                nodes.pop_back();
                selection.form = match_form::result;
                auto wrap = [&](node_id value) {
                    const auto site = nodes[value.index].span;
                    const auto id = add(site.offset, return_statement{ value });
                    nodes[id.index].span = site;
                    return id;
                };
                for (auto& arm : selection.arms) arm.body = wrap(arm.body);
                if (selection.fallback) selection.fallback = wrap(*selection.fallback);
                co_return add(start, std::move(selection));
            }
            co_return add(start, return_statement{ expression });
        }

        parse_task parser::parse_throw() {
            const auto keyword = co_await take();
            const auto value = co_await parse_expression();
            co_return add(keyword.offset, throw_statement{ value });
        }

        parse_task parser::parse_value_block() {
            co_await expect(open_brace, msg::expected_block);
            const auto result = co_await parse_expression();
            if (current.kind == semicolon) co_await take();
            co_await expect(close_brace, msg::expected_try_value);
            co_return result;
        }

        parse_task parser::parse_try(line_mode mode, bool statement, bool allow_fallback) {
            if (statement) {
                const auto next = co_await next_kind();
                if (next != open_brace) co_return co_await parse_expression_statement(mode, false);
            }
            const auto keyword = co_await take();
            const auto start = keyword.offset;
            if (current.kind == bang || current.kind == question) {
                const auto op = co_await take();
                const auto operand = co_await parse_expression(prefix, mode);
                try_expression attempt{ op.kind == bang ? try_kind::forced : try_kind::optional, operand, {} };
                if (op.kind == question && allow_fallback && current.kind == coalesce &&
                    (mode != line_mode::statement || !line_break_before_current())) {
                    co_await take();
                    attempt.kind = try_kind::fallback;
                    const auto fallback = co_await parse_expression(fallback_precedence, mode);
                    attempt.handlers.push_back({ {}, {}, fallback });
                }
                co_return add(start, std::move(attempt));
            }

            // Plain prefix try marks ordinary propagation. Keep the operand
            // intact so ownership, nodiscard and exception inference apply.
            if (current.kind != open_brace) co_return co_await parse_expression(prefix, mode);

            try_expression attempt{ statement ? try_kind::statement : try_kind::value, {}, {} };
            if (statement) attempt.body = co_await parse_block();
            else attempt.body = co_await parse_value_block();
            if (current.kind != catch_keyword) report(msg::expected_catch);
            while (current.kind == catch_keyword) {
                if (!attempt.handlers.empty() && !attempt.handlers.back().pattern) report(msg::catch_after_all);
                co_await take();
                exception_handler handler{};
                const auto start_locals = local_names.size();
                if (current.kind == open_parenthesis) {
                    co_await take();
                    const auto first = co_await expect(identifier, msg::expected_handler);
                    if (current.kind == colon) {
                        co_await take();
                        const auto type = co_await parse_path(msg::expected_variable_type, false);
                        handler.pattern = add(type.offset, caught_value{ type });
                        handler.binding = add(first.offset, variable_declaration{ val_keyword, span_of(first), type, *handler.pattern });
                        if (!instruction_sets.empty()) local_names.push_back(first.text(source));
                    } else {
                        auto qualifier = span_of(first);
                        while (current.kind == dot) {
                            const auto separator = co_await take();
                            const auto member = co_await expect(identifier, msg::expected_member);
                            if (current.kind != dot) {
                                handler.pattern = add(first.offset, qualified_name_expression{ qualifier, separator.offset, span_of(member) });
                                break;
                            }
                            qualifier.length = previous_end - first.offset;
                        }
                        if (!handler.pattern) report(msg::expected_handler);
                    }
                    co_await expect(close_parenthesis, msg::expected_expression_end);
                }
                if (statement) handler.body = co_await parse_block();
                else handler.body = co_await parse_value_block();
                local_names.resize(start_locals);
                attempt.handlers.push_back(handler);
            }
            co_return add(start, std::move(attempt));
        }

        parser_task<bool> parser::read_instruction(assembly_expression& code) {
            if (code.bound_operands || current.kind != identifier) co_return false;
            const auto name = current.text(source);
            const bool label = name == "label";
            auto candidate = [&](instruction_set target) {
                if (!code.instructions.empty() && target != code.target) return false;
                return label || find_instruction_name(target, name) != nullptr;
            };
            if (!std::ranges::any_of(instruction_sets, candidate) || (co_await next_kind()) != open_parenthesis) co_return false;

            // The operands disambiguate a physical register from a value call.
            // Replay the original tokens for ordinary expressions, including
            // those that crossed a lexer chunk boundary.
            const auto end = previous_end;
            const auto kind = previous_kind;
            std::vector<token> scanned;
            scanned.push_back(co_await take());
            const bool adjacent = !line_break_before_current();
            scanned.push_back(co_await take());
            unsigned depth = 1;
            unsigned braces = 0;
            while (current.kind != end_of_file && current.kind != semicolon) {
                if (current.kind == close_brace && !braces) break;
                if (current.kind == open_brace) ++braces;
                if (current.kind == close_brace) --braces;
                if (current.kind == open_parenthesis) ++depth;
                if (current.kind == close_parenthesis && !--depth) break;
                scanned.push_back(co_await take());
            }

            const auto operands = std::span(scanned).subspan(2);
            std::optional<instruction_set> selected;
            bool ambiguous = false;
            bool statement = adjacent && !depth;
            if (statement) {
                // A member, subscript or infix continuation belongs to a
                // value expression, even if the call spells an instruction.
                const auto next = co_await next_kind();
                const auto after = current.offset + current.length;
                const auto gap = source.substr(after, lookahead.front().offset - after);
                const bool same_line = gap.find_first_of("\r\n") == std::string_view::npos;
                if (next == dot || next == double_ampersand || next == double_pipe ||
                    (same_line && (next == open_bracket || infix_precedence(next) != not_an_operator))) statement = false;
            }
            bool bound = false;
            bool explicit_register = false;
            for (std::size_t i = 0; i + 1 < operands.size(); ++i) {
                if (operands[i].text(source) == register_operand_name && operands[i + 1].kind == open_parenthesis)
                    explicit_register = true;
            }
            if (statement) {
                for (const auto target : instruction_sets) {
                    if (!candidate(target)) continue;
                    if (!label && !(native_instructions(target) && explicit_register) &&
                        !direct_instruction(*find_instruction_name(target, name), operands, source, local_names)) continue;
                    if (selected) ambiguous = true;
                    else selected = target;
                }
            }
            if (selected && native_instructions(*selected) && !label) {
                const auto& op = *find_instruction_name(*selected, name);
                bound = explicit_register;
                // Only data operands of a supported register binding can refer
                // to locals. A condition or system register can share a name.
                const auto count = register_operand_count(*selected, op.mnemonic);
                for (std::size_t i = 0, index = 0; !bound && i < operands.size() && index < count; ++i) {
                    if (operands[i].kind == comma) ++index;
                    if ((i == 0 || operands[i - 1].kind == comma) &&
                        (i + 1 == operands.size() || operands[i + 1].kind == comma) &&
                        !branch_operand(op, index) && std::ranges::contains(local_names, operands[i].text(source)))
                        bound = true;
                }
                if (bound && !code.instructions.empty()) selected.reset();
            }
            if (!selected) {
                lookahead.push_front(current);
                lookahead.insert(lookahead.begin(), scanned.begin() + 1, scanned.end());
                current = scanned.front();
                previous_end = end;
                previous_kind = kind;
                co_return false;
            }
            const auto start = scanned.front().offset;
            co_await take();
            const auto mnemonic = label ? name : find_instruction_name(*selected, name)->mnemonic;
            assembly_instruction instruction{ { start, previous_end - start }, std::string(mnemonic), {} };
            const auto diagnose = [&](message_id<0> message) {
                output.syntax_diagnostics.push_back({ instruction.span, output.language(message) });
            };
            if (ambiguous) diagnose(msg::instruction_ambiguous);
            if (constant_blocks) diagnose(msg::instruction_context);
            if (!instruction_operands(*selected, operands, source, instruction.operands) ||
                (label && (operands.size() != 1 || operands.front().kind != identifier))) diagnose(msg::instruction_syntax);
            code.target = *selected;
            code.bound_operands = bound;
            code.instructions.push_back(std::move(instruction));
            code.terminates = ends_sequence(code.target, mnemonic);
            co_return true;
        }

        parse_task parser::parse_expression_statement(line_mode mode, bool in_block) {
            if (co_await starts_match()) co_return co_await parse_match(match_form::statement);
            const auto start = current.offset;
            if (!machine_body && !instruction_sets.empty() && mode == line_mode::statement && current.kind == identifier) {
                assembly_expression code{};
                while (co_await read_instruction(code)) {
                    if (!in_block || (current.kind != semicolon && !line_break_before_current())) break;
                    while (current.kind == semicolon) co_await take();
                }
                if (!code.instructions.empty()) {
                    check_instruction_labels(code, output);
                    const auto expression = add(start, std::move(code));
                    co_return add(start, expression_statement{ expression });
                }
            }
            const bool discarded = current.kind == discard_keyword;
            if (discarded) co_await take();
            const auto expression = co_await parse_expression(assignment, mode);
            co_return add(start, expression_statement{ expression, false, discarded });
        }

        precedence infix_precedence(token_kind kind) noexcept {
            switch (kind) {
                case equals:
                case plus_equals:
                case minus_equals:
                case star_equals:
                case slash_equals:
                case percent_equals:
                case shift_left_equals:
                case shift_right_equals:
                case ampersand_equals:
                case pipe_equals:
                case hat_equals: return assignment;

                case coalesce: return fallback_precedence;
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

                case shift_left:
                case shift_right: return shift;

                case plus:
                case minus: return addition;

                case star:
                case slash:
                case percent: return multiplication;

                default: return not_an_operator;
            }
        }

        bool is_prefix_operator(token_kind kind) noexcept {
            return kind == ampersand || kind == star || kind == plus || kind == minus || kind == bang || kind == tilde;
        }

        parse_task parser::parse_expression(int minimum_precedence, line_mode mode) {
            const auto start = current.offset;
            node_id left;
            if (current.kind == try_keyword) {
                left = co_await parse_try(mode, false, minimum_precedence <= fallback_precedence);
            } else if (is_prefix_operator(current.kind)) {
                const auto operation = co_await take();
                const auto operand = co_await parse_expression(prefix, mode);
                left = add(start, unary_expression{ operation.kind, operand, span_of(operation) });
            } else {
                left = co_await parse_primary(mode);
                while (current.kind == dot || ((current.kind == open_bracket || current.kind == open_parenthesis) &&
                       (mode == line_mode::parenthesized || !line_break_before_current()))) {
                    if (current.kind == open_parenthesis) {
                        call_expression invoke{ output.tree[left].span, { left } };
                        invoke.invoke_value = true;
                        left = co_await parse_arguments(start, std::move(invoke));
                        continue;
                    }
                    if (current.kind == dot) {
                        const auto separator = co_await take();
                        const auto member = co_await expect(identifier, msg::expected_member);
                        const auto span = member.length ? span_of(member) : source_span{ separator.offset + 1, 0 };
                        if (machine_body && span.text(source) == "use_register" && current.kind == open_parenthesis) {
                            co_await take();
                            const auto array = co_await parse_expression(assignment, line_mode::parenthesized);
                            co_await expect(close_parenthesis, msg::expected_arguments_end);
                            left = add(start, call_expression{ span, { left, array }, instruction_kind::use_register });
                            continue;
                        }
                        auto templates = co_await parse_call_templates();
                        if (!machine_body && (current.kind == open_parenthesis ||
                            (current.kind == open_brace && !line_break_before_current()))) {
                            left = co_await parse_method(start, left, span, std::move(templates));
                            continue;
                        }
                        left = add(start, unary_expression{ dot, left, span });
                        continue;
                    }
                    const auto bracket = co_await take();
                    const auto begin = co_await parse_expression(assignment, line_mode::parenthesized);
                    if (current.kind != range_until) {
                        co_await expect(close_bracket, msg::expected_subscript_end);
                        left = add(start, subscript_expression{ left, begin });
                        continue;
                    }
                    co_await expect(range_until, msg::expected_bit_interval);
                    const auto end = co_await parse_expression(assignment, line_mode::parenthesized);
                    co_await expect(close_bracket, msg::expected_bit_end);
                    left = add(start, unary_expression{ open_bracket, left, span_of(bracket), bit_interval{ begin, end } });
                }
            }

            while (true) {
                const auto level = infix_precedence(current.kind);
                if (mode == line_mode::match_label && current.kind == minus && (co_await next_kind()) == greater)
                    co_return left;
                if (level < minimum_precedence || (mode == line_mode::template_argument && current.kind == greater)) {
                    co_return left;
                }

                if (mode == line_mode::statement && current.kind != double_ampersand && current.kind != double_pipe && line_break_before_current()) {
                    co_return left;
                }

                // Machine bodies can also assign through a writable record field.
                if (level == assignment) {
                    const bool field = std::holds_alternative<qualified_name_expression>(output.tree[left].value);
                    const auto& target = output.tree[left].value;
                    const auto* unary = std::get_if<unary_expression>(&target);
                    if (!field && !std::holds_alternative<name_expression>(target) &&
                        !std::holds_alternative<subscript_expression>(target) && !(unary && (unary->operation == star || unary->operation == dot))) {
                        report(msg::expected_target);
                    }
                    const auto operation = co_await take();
                    const auto value = co_await parse_expression(assignment, mode);
                    if (operation.kind == equals) {
                        if (auto* subscript = std::get_if<subscript_expression>(&output.tree.nodes[left.index].value))
                            subscript->assignment_target = true;
                    }
                    left = add(start, assignment_expression{ left, operation.kind, value, span_of(operation) });
                } else {
                    const auto operation = co_await take();
                    const auto right = co_await parse_expression(level == fallback_precedence ? level : level + 1, mode);
                    left = add(start, binary_expression{ left, operation.kind, right, span_of(operation) });
                }
            }
        }

        bool is_cast_type(const syntax_node& node, std::string_view source) {
            if (std::holds_alternative<name_expression>(node.value)) return lookup_type(node.span.text(source)) != type_symbol::error;
            if (const auto* call = std::get_if<call_expression>(&node.value)) {
                const auto name = call->name.text(source);
                return name == "bitint" || name == "ubitint";
            }
            return false;
        }

        bool starts_operand(token_kind kind) {
            return kind == noexcept_keyword || kind == try_keyword || is_prefix_operator(kind) || kind == identifier || kind == open_parenthesis || kind == number ||
                   kind == wide_number || kind == floating_number || kind == true_keyword || kind == false_keyword || kind == string_literal || kind == character_literal;
        }

        parse_task parser::parse_primary(line_mode mode) {
            const auto start = current.offset;
            switch (current.kind) {
                case noexcept_keyword: {
                    co_await take();
                    co_await expect(open_parenthesis, msg::expected_parameters);
                    const auto operand = co_await parse_expression(assignment, line_mode::parenthesized);
                    co_await expect(close_parenthesis, msg::expected_expression_end);
                    co_return add(start, noexcept_expression{ operand });
                }
                case open_brace: {
                    co_await take();
                    if (co_await starts_lambda()) co_return co_await parse_lambda(start);
                    array_expression array;
                    while (current.kind != close_brace && current.kind != end_of_file) {
                        array.elements.push_back(co_await parse_expression(assignment, line_mode::parenthesized));
                        if (current.kind != comma) break;
                        co_await take();
                    }
                    co_await expect(close_brace, msg::expected_array_end);
                    co_return add(start, std::move(array));
                }
                case identifier:
                    if (current.text(source) == "match" && (co_await starts_match()))
                        co_return co_await parse_match(match_form::value);
                    if (current.text(source) == "requires" && (co_await next_kind()) == open_brace) {
                        co_await take();
                        auto query = co_await parse_constraint(true);
                        co_return query_node(start, std::move(query));
                    }
                    if (current.text(source) == "nullptr") {
                        co_await take();
                        co_return add(start, null_expression{});
                    }
                    if (current.text(source) == "sizeof" || current.text(source) == "alignof" || current.text(source) == "offsetof") {
                        const auto op = co_await take();
                        co_await expect(open_parenthesis, msg::expected_parameters);
                        if (op.text(source) != "offsetof" && !machine_body && machine_tokens.empty() && !(co_await layout_type_only())) {
                            const auto operand = co_await parse_expression(assignment, line_mode::parenthesized);
                            co_await expect(close_parenthesis, msg::expected_expression_end);
                            co_return add(start, layout_expression{ {}, op.text(source) == "alignof", {}, operand });
                        }
                        const auto type = co_await parse_path(msg::expected_variable_type);
                        source_span field{};
                        if (op.text(source) == "offsetof") {
                            co_await expect(comma, msg::offset_field);
                            field = co_await parse_path(msg::offset_field, false);
                        }
                        co_await expect(close_parenthesis, msg::expected_expression_end);
                        co_return add(start, layout_expression{ type, op.text(source) == "alignof", field });
                    }
                    co_return co_await parse_name_or_call(mode);
                case open_parenthesis: {
                    co_await take();
                    const auto next = source.find_first_not_of(" \r\n\t", current.offset + current.length);
                    if ((current.text(source) == "view" && (co_await next_kind()) == identifier) || current.text(source) == "volatile" ||
                        (current.kind == identifier && (lookup_type(current.text(source)) != type_symbol::error || type_parameter(current.text(source))) &&
                         next != std::string_view::npos && source[next] == '*') ||
                        (current.kind == identifier && !machine_body && (co_await starts_pointer_cast()))) {
                        const auto type = co_await parse_path(msg::expected_variable_type);
                        co_await expect(close_parenthesis, msg::expected_expression_end);
                        const auto operand = co_await parse_expression(prefix, mode);
                        co_return add(start, unary_expression{ open_parenthesis, operand, type });
                    }
                    // Wait for the closing parenthesis before deciding between
                    // grouping and a cast, even across streamed token chunks.
                    auto& nodes = output.tree.nodes;
                    const auto first = nodes.size();
                    const auto expression = co_await parse_expression(assignment, line_mode::parenthesized);
                    const auto close = co_await expect(close_parenthesis, msg::expected_expression_end);
                    if (close.length && starts_operand(current.kind) && (is_cast_type(nodes[expression.index], source) ||
                        (std::holds_alternative<name_expression>(nodes[expression.index].value) && type_parameter(nodes[expression.index].span.text(source))))) {
                        const auto type = nodes[expression.index].span;
                        nodes.resize(first);
                        const auto operand = co_await parse_expression(prefix, mode);
                        co_return add(start, unary_expression{ open_parenthesis, operand, type });
                    }
                    co_return add(start, parenthesized_expression{ expression });
                }
                case true_keyword:
                case false_keyword: {
                    const auto keyword = co_await take();
                    co_return add(start, literal_expression{ keyword.kind == true_keyword });
                }
                case ellipsis:
                    if (active_patterns.empty() || !active_patterns.back().pack || mode != line_mode::parenthesized)
                        report(msg::fold_invalid);
                    co_await take();
                    co_return add(start, fold_marker{});
                case wide_number:
                    co_await take();
                    co_return add(start, literal_expression{ wide_integer_literal{} });
                case number: {
                    const auto literal = co_await take();
                    co_return add(start, literal_expression{ literal.integer_value });
                }
                case floating_number: {
                    const auto literal = co_await take();
                    co_return add(start, literal_expression{ literal.floating_value });
                }
                case character_literal: {
                    const auto literal = co_await take();
                    const auto spelling = literal.text(source);
                    const auto quote = spelling.find('\'');
                    const auto width = spelling.front() == 'U' ? 32u : quote == 1 ? 16u : 8u;
                    const auto contents = spelling.substr(quote + 1, spelling.size() - quote - 2);
                    const auto unit = decode_character(contents);
                    if (!unit) {
                        output.syntax_diagnostics.push_back({ span_of(literal), output.language(msg::character_unit) });
                        co_return add(start, error_expression{});
                    }
                    // A raw hex escape names a code unit. Other spellings must
                    // encode a complete scalar in that single unit.
                    const auto limit = width == 8 && !contents.starts_with("\\x") ? 0x7fu : (std::uint64_t{1} << width) - 1;
                    if (*unit > limit) {
                        output.syntax_diagnostics.push_back({ span_of(literal), output.language(width == 8 ? msg::character_width8 : msg::character_width16) });
                        co_return add(start, error_expression{});
                    }
                    co_return add(start, literal_expression{ character_value{ width, *unit } });
                }
                case string_literal: {
                    const auto literal = co_await take();
                    const auto spelling = literal.text(source);
                    const auto quote = spelling.find('"');
                    const bool c_string = spelling.front() == 'c';
                    const auto prefix = spelling.substr(c_string, quote - c_string);
                    const unsigned width = prefix == "U" ? 32 : prefix == "u" ? 16 : 8;
                    std::string decoded, encoded;
                    if (c_string && !decode_c_string(spelling.substr(quote + 1, spelling.size() - quote - 2), decoded)) {
                        output.syntax_diagnostics.push_back({ span_of(literal), output.language(msg::c_string_literal) });
                        co_return add(start, error_expression{});
                    }
                    const auto bytes = c_string ? std::string_view(decoded) : literal.string_value(source, decoded);
                    const bool valid = width == 8 ? encode_literal<char>(bytes, encoded) :
                                       width == 16 ? encode_literal<char16_t>(bytes, encoded) : encode_literal<char32_t>(bytes, encoded);
                    if (!valid) {
                        output.syntax_diagnostics.push_back({ span_of(literal), output.language(msg::text_encoding) });
                        co_return add(start, error_expression{});
                    }
                    if (c_string) {
                        if (width == 8) encoded = std::move(decoded);
                        encoded.append(width / 8, '\0');
                        co_return add(start, literal_expression{ std::move(encoded), width, true });
                    }
                    if (width != 8) co_return add(start, literal_expression{ std::move(encoded), width });
                    if (literal.has_escapes) co_return add(start, literal_expression{ std::move(decoded) });
                    co_return add(start, literal_expression{ source_span{ start + quote + 1, bytes.size() } });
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

        // A named pointer cast can precede its type declaration. Require the
        // closing ')' after the stars so (x * y) stays a multiplication.
        parser_task<bool> parser::layout_type_only() {
            if (current.kind == extern_keyword) co_return true;
            if (current.kind == open_parenthesis) {
                // Distinguish a function type from a grouped expression.
                const auto end = previous_end;
                const auto kind = previous_kind;
                std::vector<token> scanned;
                unsigned depth = 0;
                do {
                    if (current.kind == open_parenthesis) ++depth;
                    if (current.kind == close_parenthesis) --depth;
                    scanned.push_back(co_await take());
                } while (depth && current.kind != end_of_file && current.kind != semicolon);
                const bool arrow = current.kind == minus && (co_await next_kind()) == greater;
                lookahead.push_front(current);
                lookahead.insert(lookahead.begin(), scanned.begin() + 1, scanned.end());
                current = scanned.front();
                previous_end = end;
                previous_kind = kind;
                co_return arrow;
            }
            if (current.kind != identifier) co_return false;
            const auto word = current.text(source);
            const auto next = co_await next_kind();
            if ((word == "view" || word == "volatile") && next == identifier) co_return true;
            if ((word == "bitint" || word == "ubitint") && next == open_parenthesis) co_return true;
            if ((lookup_type(word) != type_symbol::error || type_parameter(word)) &&
                (next == close_parenthesis || next == open_bracket || next == question)) co_return true;
            co_return co_await starts_pointer_cast(true);
        }

        parser_task<bool> parser::starts_pointer_cast(bool layout) {
            const auto next = co_await next_kind();
            const bool sized_integer = next == open_parenthesis && (current.text(source) == "bitint" || current.text(source) == "ubitint");
            if (next != star && next != dot && next != less && !sized_integer) co_return false;
            const auto end = previous_end;
            const auto kind = previous_kind;
            std::vector<token> scanned;
            scanned.push_back(co_await take());
            if (sized_integer) {
                scanned.push_back(co_await take());
                if (current.kind == number || current.kind == identifier) scanned.push_back(co_await take());
                if (current.kind == close_parenthesis) scanned.push_back(co_await take());
            }
            while (current.kind == dot) {
                scanned.push_back(co_await take());
                if (current.kind != identifier) break;
                scanned.push_back(co_await take());
            }
            unsigned depth = 0;
            if (current.kind == less) {
                do {
                    if (current.kind == less) ++depth;
                    if (current.kind == greater) --depth;
                    if (current.kind == shift_right && depth > 1) depth -= 2;
                    scanned.push_back(co_await take());
                } while (depth && current.kind != end_of_file && current.kind != close_parenthesis &&
                         current.kind != semicolon && current.kind != close_brace && current.kind != open_brace);
            }
            while (current.kind == star || current.text(source) == "view" || current.text(source) == "volatile")
                scanned.push_back(co_await take());
            const bool suffix = layout && (current.kind == open_bracket || current.kind == question);
            const bool cast = !depth && (current.kind == close_parenthesis || suffix) && (scanned.back().kind == star ||
                (layout && (scanned.back().kind == greater || scanned.back().kind == shift_right)) ||
                (scanned.size() >= 2 && scanned.back().text(source) == "view" && scanned[scanned.size() - 2].kind == star));
            lookahead.push_front(current);
            lookahead.insert(lookahead.begin(), scanned.begin() + 1, scanned.end());
            current = scanned.front();
            previous_end = end;
            previous_kind = kind;
            co_return cast;
        }

        // A call needs '(' after '>'. A concept application can end at '>'
        // when followed by an expression boundary. Replay a failed lookahead
        // so ordinary comparisons keep their precedence and diagnostics.
        parser_task<bool> parser::starts_template_call(bool allow_concept) {
            const auto end = previous_end;
            const auto kind = previous_kind;
            std::vector<token> scanned;
            std::vector<std::size_t> split_shifts;
            unsigned parentheses = 0;
            unsigned angles = 0;
            bool call = false;
            while (current.kind != end_of_file && current.kind != semicolon &&
                   current.kind != open_brace && current.kind != close_brace) {
                if (!parentheses && current.kind == less) ++angles;
                if (!parentheses && current.kind == shift_right && angles > 1) {
                    split_shifts.push_back(scanned.size());
                    token close = current;
                    close.kind = greater;
                    close.length = 1;
                    scanned.push_back(close);
                    --angles;
                    ++current.offset;
                    --current.length;
                    current.kind = greater;
                }
                if (!parentheses && current.kind == greater && --angles == 0) {
                    scanned.push_back(co_await take());
                    call = current.kind == open_parenthesis || trailing_lambda() || (allow_concept &&
                        (current.kind == double_ampersand || current.kind == double_pipe || current.kind == close_parenthesis ||
                         current.kind == close_brace || current.kind == semicolon || current.kind == end_of_file ||
                         current.kind == comma || current.kind == double_equals || current.kind == bang_equals ||
                         current.kind == open_brace || current.kind == equals ||
                         (current.kind == identifier && (current.text(source) == "requires" || current.text(source) == "ensures")) ||
                         line_break_before_current()));
                    break;
                }
                if (current.kind == open_parenthesis) ++parentheses;
                if (current.kind == close_parenthesis) {
                    if (!parentheses) break;
                    --parentheses;
                }
                scanned.push_back(co_await take());
            }
            if (!call && !split_shifts.empty()) {
                // A failed lookahead must preserve each original shift operator.
                std::size_t write = 0, split = 0;
                for (std::size_t i = 0; i < scanned.size(); ++i) {
                    auto item = scanned[i];
                    if (split < split_shifts.size() && i == split_shifts[split]) {
                        item.kind = shift_right;
                        item.length += scanned[++i].length;
                        ++split;
                    }
                    scanned[write++] = item;
                }
                scanned.resize(write);
            }
            lookahead.push_front(current);
            lookahead.insert(lookahead.begin(), scanned.begin() + 1, scanned.end());
            current = scanned.front();
            previous_end = end;
            previous_kind = kind;
            co_return call;
        }

        parser_task<std::vector<node_id>> parser::parse_call_templates(bool allow_concept) {
            std::vector<node_id> template_arguments;
            if (!machine_body && machine_tokens.empty() && current.kind == less && current.offset == previous_end &&
                (co_await starts_template_call(allow_concept))) {
                co_await take();
                for (;;) {
                    // A bare name may denote either a type or a constant. The
                    // binder has both the lexical scope and the primary template.
                    const auto next = lookahead.empty() ? end_of_file : lookahead.front().kind;
                    const auto word = current.text(source);
                    bool type = current.kind == identifier &&
                        (next == comma || next == greater || word == "bitint" || word == "ubitint" || word == "volatile");
                    if (current.kind == identifier && (next == star || next == dot || next == open_bracket)) {
                        auto it = lookahead.begin();
                        while (it != lookahead.end() && it->kind == dot) {
                            ++it;
                            if (it != lookahead.end() && it->kind == identifier) ++it;
                        }
                        while (it != lookahead.end() && (it->kind == star || it->text(source) == "view" || it->text(source) == "volatile")) ++it;
                        type = it != lookahead.end() && (it->kind == comma || it->kind == greater || it->kind == open_bracket);
                    }
                    if (next == less && current.kind == identifier) {
                        unsigned depth = 0;
                        for (auto it = lookahead.begin(); it != lookahead.end(); ++it) {
                            if (it->kind == less) ++depth;
                            if (it->kind == greater && --depth == 0) {
                                ++it;
                                type = it != lookahead.end() && (it->kind == comma || it->kind == greater);
                                break;
                            }
                        }
                    }
                    const bool qualified_type = current.kind == mut_keyword ||
                        (current.kind == identifier && word == "view" && next == identifier);
                    if (type || qualified_type) {
                        const auto start = current.offset;
                        if (qualified_type) co_await take();
                        co_await parse_path(msg::expected_template_parameter);
                        template_arguments.push_back(add(start, name_expression{ true }));
                    } else {
                        template_arguments.push_back(co_await parse_expression(assignment, line_mode::template_argument));
                    }
                    if (current.kind != comma) break;
                    co_await take();
                }
                co_await expect(greater, msg::expected_template_end);
            }
            co_return template_arguments;
        }

        // Until a colon or arrow, a list of names can also start an array.
        // Stop at the first other token, including the '-' of a subtraction.
        parser_task<bool> parser::starts_lambda() {
            // Register groups replay a private token buffer. Lambda lookahead
            // would put those tokens back into the surrounding source stream.
            if (machine_body || !machine_tokens.empty() || (current.kind != identifier && current.kind != minus)) co_return false;
            const auto end = previous_end;
            const auto kind = previous_kind;
            std::vector<token> scanned;
            while (current.kind == identifier) {
                scanned.push_back(co_await take());
                if (current.kind != comma) break;
                scanned.push_back(co_await take());
            }
            bool lambda = current.kind == colon;
            if (current.kind == minus) {
                scanned.push_back(co_await take());
                lambda = current.kind == greater;
            }
            lookahead.push_front(current);
            lookahead.insert(lookahead.begin(), scanned.begin() + 1, scanned.end());
            current = scanned.front();
            previous_end = end;
            previous_kind = kind;
            co_return lambda;
        }

        parse_task parser::parse_lambda(std::size_t start, bool explicit_parameters, bool trailing) {
            std::vector<parameter> parameters;
            source_span arrow{ start, 1 };
            if (explicit_parameters) {
                while (current.kind == identifier) {
                    const auto name = span_of(co_await take());
                    source_span type{ name.offset + name.length, 0 };
                    if (current.kind == colon) {
                        co_await take();
                        type = co_await parse_path(msg::expected_parameter_type);
                    }
                    parameters.push_back({ name, type });
                    if (current.kind != comma) break;
                    co_await take();
                    if (current.kind != identifier) report(msg::expected_parameter_name);
                }
                const auto dash = co_await expect(minus, msg::lambda_arrow);
                const auto tip = co_await expect(greater, msg::lambda_arrow);
                if (tip.length && tip.offset != dash.offset + dash.length) report(msg::lambda_arrow);
                arrow = { dash.offset, dash.length + tip.length };
            }
            const auto first = output.tree.nodes.size();
            // A trailing closure shares the explicit unsafe scope of its call.
            // Its returns always belong to the closure, even during result deduction.
            const auto saved_depth = unsafe_depth;
            if (!trailing) unsafe_depth = 0;
            const auto saved_returns = value_returns;
            const auto block = co_await parse_block_contents(arrow.offset, true);
            value_returns = saved_returns;
            unsafe_depth = saved_depth;
            const auto count = output.tree.nodes.size() - first;
            if (!explicit_parameters) {
                for (auto i = output.tree.nodes.size(); i > first;) {
                    const auto& node = output.tree.nodes[--i];
                    if (const auto* nested = std::get_if<lambda_expression>(&node.value)) {
                        i = nested->body.index + 1 - nested->body_nodes;
                        continue;
                    }
                    auto name = node.span;
                    if (const auto* path = std::get_if<qualified_name_expression>(&node.value)) name = path->qualifier;
                    else if (!std::holds_alternative<name_expression>(node.value)) continue;
                    if (name.text(source) == "it") {
                        parameters.push_back({ name, {} });
                        break;
                    }
                }
            }
            function_declaration function{ arrow, std::move(parameters), {}, block };
            function.contracts.file_private = true;
            function.is_lambda = true;
            const auto& statements = std::get<block_statement>(output.tree[block].value).statements;
            if (!statements.empty()) {
                auto& last = output.tree.nodes[statements.back().index].value;
                if (const auto* expr = std::get_if<expression_statement>(&last); expr && !expr->discarded && !expr->requires_constant) {
                    last = return_statement{ expr->expression };
                    function.expression_body = true;
                }
            }
            const auto declaration = add(start, std::move(function));
            co_return add(start, lambda_expression{ declaration, block, count });
        }

        parse_task parser::parse_arguments(std::size_t start, call_expression call, bool allow_trailing) {
            if (current.kind == open_parenthesis) {
                co_await take();
                while (current.kind != close_parenthesis && current.kind != end_of_file) {
                    if (current.kind == identifier && (co_await next_kind()) == colon) {
                        call.labels.push_back(span_of(co_await take()));
                        co_await take();
                    } else if (!call.labels.empty()) {
                        report(msg::positional_after_named);
                    }
                    const auto argument = co_await parse_expression(assignment, line_mode::parenthesized);
                    call.arguments.push_back(argument);
                    const auto* name = std::get_if<name_expression>(&output.tree[argument].value);
                    if (!call.labels.empty() && name && name->expand) report(msg::named_pack);
                    if (current.kind != comma) break;
                    co_await take();
                }
                co_await expect(close_parenthesis, msg::expected_arguments_end);
            }
            if (allow_trailing && trailing_lambda()) {
                const auto brace = co_await take();
                const bool parameters = co_await starts_lambda();
                const auto lambda = co_await parse_lambda(brace.offset, parameters, true);
                call.arguments.push_back(lambda);
                call.trailing_lambda = true;
            }
            co_return add(start, std::move(call));
        }

        parse_task parser::parse_method(std::size_t start, node_id receiver, source_span member, std::vector<node_id> templates) {
            if (current.kind == open_brace && templates.empty()) {
                co_await take();
                source_span parameter{ current.offset, 0 };
                // Look past '-' without consuming a subtraction such as it - 1.
                if (current.kind == identifier && (co_await next_kind()) == minus) {
                    const auto end = previous_end;
                    const auto kind = previous_kind;
                    const auto first = co_await take();
                    if ((co_await next_kind()) == greater) {
                        parameter = span_of(first);
                        co_await take();
                        co_await take();
                    } else {
                        lookahead.push_front(current);
                        current = first;
                        previous_end = end;
                        previous_kind = kind;
                    }
                }
                const auto item = add(parameter.offset, variable_declaration{ val_keyword, parameter, {}, receiver, false, true, member });
                output.tree.nodes[item.index].span = parameter;
                const auto body = co_await parse_expression(assignment, line_mode::parenthesized);
                if (current.kind == semicolon) co_await take();
                co_await expect(close_brace, msg::expected_block_end);
                co_return add(start, call_expression{ member, { item, body }, instruction_kind::trailing_block, 0, {}, true });
            }
            call_expression call{ member, { receiver }, text_method(member.text(source)), 0, std::move(templates), true };
            co_return co_await parse_arguments(start, std::move(call));
        }

        parse_task parser::parse_name_or_call(line_mode mode) {
            const auto first = co_await take();
            auto name = span_of(first);
            qualified_name_expression qualified{};
            std::vector<qualified_name_expression> prefixes;
            while (current.kind == dot) {
                // Keep the receiver of a register request and each successive
                // operand projection as an expression with its own source range.
                if (machine_body && !machine_tokens.empty()) {
                    const auto next = machine_tokens.front().text(source);
                    const auto previous = qualified.member.text(source);
                    const bool encoding = qualified.member.length && (std::string_view("encoding").starts_with(next) || machine_tokens.front().kind != identifier);
                    if (next == "use_register" || encoding || previous == "left" || previous == "right") break;
                }
                const auto separator = co_await take();
                const auto member = co_await expect(identifier, msg::expected_member);
                const auto span = member.length ? span_of(member) : source_span{ separator.offset + 1, 0 };
                if (!machine_body && qualified.qualifier.length) prefixes.push_back(qualified);
                qualified = { name, separator.offset, span };
                name.length = previous_end - name.offset;
                if (!member.length) break;
            }
            if (!machine_body && current.kind == identifier && current.text(source) == "is" && !line_break_before_current()) {
                co_await take();
                auto query = std::make_shared<constraint_expression>();
                query->subject = name;
                query->application = co_await parse_path(msg::expected_native_name);
                query->span = { first.offset, previous_end - first.offset };
                co_return query_node(first.offset, std::move(query));
            }
            unsigned word_bits = 0;
            const bool emit = machine_body && name.text(source) == "emit" && current.kind == less;
            if (emit) {
                co_await take();
                const auto type = co_await parse_path(msg::machine_width);
                auto spelling = std::string(type.text(source));
                std::erase_if(spelling, [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; });
                const auto value = lookup_type(spelling);
                word_bits = is_unsigned_integer(value) ? integer_width(value) : machine::width(spelling);
                if (!word_bits || word_bits > 32) report(msg::machine_width);
                co_await expect(greater, msg::machine_syntax);
                if (current.kind != open_parenthesis) report(msg::machine_syntax);
            }
            const auto before = output.tree.nodes.size();
            auto template_arguments = co_await parse_call_templates(true);
            if (!template_arguments.empty() && current.kind != open_parenthesis && !trailing_lambda()) {
                output.tree.nodes.resize(before);
                auto query = std::make_shared<constraint_expression>();
                query->application = query->span = { first.offset, previous_end - first.offset };
                co_return query_node(first.offset, std::move(query));
            }
            const bool optional = current.kind == question && (co_await next_kind()) == dot;
            if (optional) {
                co_await take();
                co_await take();
                call_expression invocation{ name, {}, instruction_kind::none, 0, std::move(template_arguments) };
                invocation.optional_import = true;
                if (current.kind != open_parenthesis) {
                    report(msg::expected_parameters);
                    co_return add(name.offset, std::move(invocation));
                }
                co_return co_await parse_arguments(name.offset, std::move(invocation));
            }
            const bool call = (current.kind == open_parenthesis && (!template_arguments.empty() || mode != line_mode::statement || !line_break_before_current())) ||
                trailing_lambda();
            auto instruction = emit ? instruction_kind::emit : instruction_kind::none;
            if (call && !machine_body) {
                if (qualified.member.length) {
                    node_id receiver;
                    if (prefixes.empty()) {
                        receiver = add(first.offset, name_expression{});
                    } else {
                        prefixes.front().path_prefix = true;
                        receiver = add(first.offset, prefixes.front());
                        for (std::size_t i = 1; i < prefixes.size(); ++i) {
                            output.tree.nodes[receiver.index].span = prefixes[i].qualifier;
                            receiver = add(first.offset, unary_expression{ dot, receiver, prefixes[i].member, {}, true });
                        }
                    }
                    output.tree.nodes[receiver.index].span = qualified.qualifier;
                    co_return co_await parse_method(first.offset, receiver, qualified.member, std::move(template_arguments));
                } else if (template_arguments.empty() && !qualified.qualifier.length && is_text(lookup_type(name.text(source)))) {
                    instruction = instruction_kind::text_construct;
                }
            }
            if (machine_body && call && qualified.qualifier.text(source) == "target") {
                if (qualified.member.text(source) == "supports") instruction = instruction_kind::supports;
                if (qualified.member.text(source) == "choose") instruction = instruction_kind::choose;
            }
            if ((constant_blocks || machine_body) && call && !qualified.qualifier.length && first.text(source) == "assert") {
                instruction = instruction_kind::constant_assertion;
            }
            if (first.text(source).starts_with("__")) {
                if (!qualified.qualifier.length && first.text(source) == "__fence" && call) {
                    instruction = instruction_kind::fence;
                } else if (!qualified.qualifier.length && first.text(source) == "__assume" && call) {
                    instruction = instruction_kind::assume;
                } else if (!qualified.qualifier.length && first.text(source) == "__assume_bounds" && call) {
                    instruction = instruction_kind::assume_bounds;
                } else if (!qualified.qualifier.length && first.text(source) == "__exclusive" && call) {
                    instruction = instruction_kind::exclusive;
                } else if (!qualified.qualifier.length && first.text(source) == "__readable" && call) {
                    instruction = instruction_kind::readable;
                } else if (!qualified.qualifier.length && first.text(source) == "__writable" && call) {
                    instruction = instruction_kind::writable;
                } else if (!qualified.qualifier.length && first.text(source) == "__aligned" && call) {
                    instruction = instruction_kind::aligned;
                } else if (!qualified.qualifier.length && (first.text(source) == "__syscall3" || first.text(source) == "__syscall6") && call) {
                    instruction = instruction_kind::native_syscall;
                } else if (!qualified.qualifier.length && first.text(source) == "__fastfail" && call) {
                    instruction = instruction_kind::fastfail;
                } else if (!qualified.qualifier.length && first.text(source) == "__exchange_acquire" && call) {
                    instruction = instruction_kind::exchange_acquire;
                } else if (!qualified.qualifier.length && first.text(source) == "__store_release" && call) {
                    instruction = instruction_kind::store_release;
                } else {
                    output.warn_reserved_identifier(first);
                }
            }
            if (!call) {
                if (qualified.qualifier.length && std::ranges::any_of(active_patterns, [&](const auto& pattern) {
                    return pattern.value_type && pattern.spelling.text(source) == first.text(source);
                })) {
                    // A value template argument need not have a runtime symbol.
                    auto receiver = add(name.offset, name_expression{});
                    prefixes.push_back(qualified);
                    for (const auto& part : prefixes) {
                        output.tree.nodes[receiver.index].span = part.qualifier;
                        receiver = add(name.offset, unary_expression{ dot, receiver, part.member });
                    }
                    co_return receiver;
                }
                if (!prefixes.empty()) {
                    // Calls keep their full namespace path. For a value, give
                    // each field its own node so it can be typed and addressed.
                    prefixes.front().path_prefix = true;
                    auto receiver = add(name.offset, prefixes.front());
                    for (std::size_t i = 1; i <= prefixes.size(); ++i) {
                        const auto& part = i == prefixes.size() ? qualified : prefixes[i];
                        output.tree.nodes[receiver.index].span = part.qualifier;
                        receiver = add(name.offset, unary_expression{ dot, receiver, part.member, {}, i < prefixes.size() });
                    }
                    co_return receiver;
                }
                if (qualified.qualifier.length) co_return add(name.offset, qualified);
                if (current.kind == ellipsis) {
                    if (active_patterns.empty() || !active_patterns.back().pack) report(msg::pack_invalid);
                    const auto id = add(name.offset, name_expression{ mode == line_mode::template_argument, true });
                    co_await take();
                    co_return id;
                }
                co_return add(name.offset, name_expression{});
            }

            std::optional<node_id> implicit_receiver;
            if (sibling_calls && !qualified.qualifier.length && instruction == instruction_kind::none) {
                implicit_receiver = add(name.offset, error_expression{});
                output.tree.nodes[implicit_receiver->index].span.length = 0;
            }
            call_expression expression{ name, {}, instruction, word_bits, std::move(template_arguments) };
            const auto invocation = co_await parse_arguments(name.offset, std::move(expression));
            if (implicit_receiver) sibling_calls->emplace_back(invocation, *implicit_receiver);
            co_return invocation;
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
    void parse_result::warn_reserved_identifier(const token& identifier) {
        syntax_diagnostics.push_back({ { identifier.offset, identifier.length }, language(msg::reserved_identifier), diagnostic_severity::warning });
    }

    bool parse_result::has_errors() const {
        return !lexical.diagnostics.empty() || std::ranges::any_of(syntax_diagnostics, [](const auto& diagnostic) {
            return diagnostic.severity == diagnostic_severity::error;
        });
    }

    std::vector<parse_result> parse_sources(std::span<const std::string_view> sources, lexer_options options) {
        return parse_sources(sources, options, {});
    }

    std::vector<parse_result> parse_sources(std::span<const std::string_view> sources, lexer_options options, const language_pack& language) {
        return detail::parse_members(sources, options, {}, language);
    }
} // namespace mamba
