#include <library_roles.h>
#include <code_analysis/parser/parser.h>
#include <code_analysis/warnings.h>

#include <messages.h>
#include <boost/nowide/utf/utf.hpp>
#include <charconv>

#include <code_analysis/binding/namespaces.h>
#include <code_analysis/binding/operators.h>
#include <code_analysis/binding/types.h>
#include <code_analysis/lexer/scan.h>
#include <code_analysis/parser/instructions.h>
#include <code_analysis/parser/parse_members.h>
#include <code_analysis/parser/parse_task.h>
#include <code_analysis/parser/syntax_children.h>
#include <code_analysis/standard_library.h>

#include <algorithm>
#include <bit>
#include <deque>
#include <map>
#include <set>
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

        // Wide literals use native code units. UTF-8 literals can continue
        // using the original source bytes when they have no escapes.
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
            conditional,
            fallback_precedence,
            disjunction,
            conjunction,
            equality,
            comparison,
            bitwise_or,
            bitwise_xor,
            bitwise_and,
            shift,
            addition,
            multiplication,
            conversion,
            prefix
        };

        precedence infix_precedence(token_kind kind) noexcept;

        // Suspended rules keep tokens by value. They never refer directly to a chunk
        // between callbacks and require the parser itself to stay in place.
        class parser {
        public:
            parser(std::size_t file_index, std::string_view source, parse_result& output, const member_consumer& on_member, member_bodies bodies) :
                file_index(file_index), source(source), output(output), on_member(on_member), bodies(bodies),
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
            member_bodies bodies;
            parse_task root;
            std::coroutine_handle<> resume_at;
            token_cursor* cursor = nullptr;
            token current{};
            std::deque<token> lookahead;
            std::vector<instruction_set> instruction_sets;
            std::vector<std::string_view> local_names;
            std::span<const template_pattern> active_patterns;
            std::optional<bool> bundled_source;

            std::set<std::string_view>* case_identifiers = nullptr;
            std::string_view active_parameter_pack;
            // Reserve a receiver before the arguments so resolving a call to
            // a later sibling method preserves expression postorder.
            std::vector<std::pair<node_id, node_id>>* sibling_calls = nullptr;

            void check_reserved_identifier(const token& name) {
                // Check the source once, only if it uses a reserved name.
                // Applications can declare their own functions in std.
                if (!bundled_source.has_value())
                    bundled_source = std::ranges::contains(all_library_sources(), source, &library_source::text);
                if (!*bundled_source) output.warn_reserved_identifier(name);
            }

            bool type_parameter(std::string_view name) const {
                return std::ranges::any_of(active_patterns, [&](const auto& pattern) {
                    const auto spelling = pattern.spelling.text(source);
                    return !pattern.value_parameter && spelling.substr(0, spelling.find_first_of("* \t\n\r")) == name;
                });
            }
            std::span<const token> machine_tokens;
            bool machine_body = false;
            std::size_t previous_end = 0;
            std::size_t value_returns = 0;
            bool returns_callback = false;
            std::optional<std::size_t> callback_brace;
            std::size_t yield_count = 0;
            property_declaration* active_property = nullptr;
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
                    if (owner.case_identifiers && value.kind == identifier) owner.case_identifiers->insert(value.text(owner.source));
                    owner.previous_end = value.offset + value.length;
                    owner.previous_kind = value.kind;
                    if (value.kind == throw_keyword || value.kind == try_keyword || value.kind == noexcept_keyword) owner.output.has_exception_syntax = true;
                    if (value.kind == constexpr_keyword || value.kind == consteval_keyword) owner.output.has_constant_evaluation = true;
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

            token_read expect(token_kind expected, message_id<0> message, token_kind alternative = bad_token) {
                if (current.kind == expected) {
                    if (expected == identifier && current.text(source).starts_with("__")) check_reserved_identifier(current);
                    return take();
                }
                report(message, syntax_diagnostic::expected_token{expected, {previous_end, 0}, alternative});
                return { *this, { expected, current.offset, 0 } };
            }

            token_read expect_list_end(message_id<0> message, token_kind closing = close_parenthesis) {
                // Keep the parser's delimiter recovery. Adjacent elements
                // on the same line may instead be missing their separator.
                switch (current.kind) {
                    case identifier: case number: case wide_number: case floating_number:
                    case string_literal: case character_literal: case true_keyword: case false_keyword:
                        if (previous_kind != comma && previous_kind != open_parenthesis && previous_kind != open_brace && !line_break_before_current())
                            return expect(closing, message, comma);
                        break;
                    default: break;
                }
                return expect(closing, message);
            }

            void report(message_id<0> message, syntax_diagnostic::repair fix = {}) {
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
                auto issue = output.diagnostic(span_of(current), message);
                issue.fix = fix;
                diagnostics.push_back(std::move(issue));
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
                report(msg::expected_separator, syntax_diagnostic::expected_token{semicolon, {previous_end, 0}, bad_token, true});
            }

            node_id add(std::size_t start, syntax_value value) {
                const auto length = previous_end > start ? previous_end - start : 0;
                auto& nodes = output.tree.nodes;
                const node_id id{ nodes.size() };
                nodes.push_back({ { start, length }, std::move(value), unsafe_depth != 0 });
                return id;
            }

            node_id add_literal(std::size_t start, literal_expression literal) {
                literal.written = true;
                return add(start, std::move(literal));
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
                const auto name = current.try_string_value(source, scratch);
                if (name == "" || name == "C") return { span_of(current), external_abi::c };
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
            bool ambiguous_specifier() const {
                return current.kind == mut_keyword || current.kind == unsafe_keyword || current.kind == noexcept_keyword ||
                    (current.kind == identifier && (current.text(source) == "view" || current.text(source) == "constant_time" || current.text(source) == "naked" || current.text(source) == "async" ||
                                                    current.text(source) == "operator" || current.text(source) == "explicit"));
            }
            parser_task<bool> starts_modified_function();
            parse_task parse_extension(compilation_unit& unit);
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
            using annotation_group = std::vector<std::vector<syntax_node>>;
            std::vector<std::pair<source_span, std::vector<syntax_node>>> pending_annotations;
            parser_task<annotation_group> parse_annotations();
            bool take_primitive(annotation_group& annotations);
            void take_shutup(annotation_group& annotations, source_span scope);
            parser_task<bool> starts_shutup() {
                co_return machine_tokens.empty() && (co_await next_kind()) == identifier && lookahead.front().text(source) == "shutup";
            }
            void annotate_function(node_id member, annotation_group& annotations);
            void attach_annotations(annotation_group& annotations, source_span subject, native_type_declaration* declaration = nullptr);
            parse_task parse_native_type(compilation_unit& unit, bool annotation = false);
            parser_task<bool> parse_accessors(compilation_unit& unit, native_type_declaration& decl, source_span receiver_type, bool initialized);
            std::optional<member_visibility> visibility_prefix() const {
                if (current.kind != identifier) return {};
                const auto word = current.text(source);
                if (word == "private") return member_visibility::private_;
                if (word == "protected") return member_visibility::protected_;
                if (word == "public") return member_visibility::public_;
                if (word == "internal") return member_visibility::internal;
                return {};
            }

            struct member_access {
                std::optional<member_visibility> visibility{};
                std::vector<friend_declaration> friends{};
            };

            parser_task<member_access> parse_access() {
                member_access access;
                if (current.kind == identifier && current.text(source) == "friend" && (co_await next_kind()) == open_parenthesis) {
                    co_await take();
                    co_await take();
                    for (;;) {
                        const auto name = co_await parse_path(msg::expected_native_name, false);
                        friend_declaration target{ path_name(name.text(source)) };
                        if (current.kind == open_parenthesis) {
                            co_await take();
                            auto& params = target.parameters.emplace();
                            while (current.kind != close_parenthesis && current.kind != end_of_file) {
                                const auto type = co_await parse_path(msg::expected_parameter_type);
                                params.push_back(path_name(type.text(source)));
                                if (current.kind != comma) break;
                                co_await take();
                            }
                            co_await expect(close_parenthesis, msg::expected_parameters_end);
                        }
                        access.friends.push_back(std::move(target));
                        if (current.kind != comma) break;
                        co_await take();
                    }
                    co_await expect(close_parenthesis, msg::expected_arguments_end);
                }
                access.visibility = visibility_prefix();
                if (access.visibility) {
                    co_await take();
                    if (const auto second = visibility_prefix()) {
                        using enum member_visibility;
                        if ((access.visibility == protected_ && *second == internal) || (access.visibility == internal && *second == protected_))
                            access.visibility = protected_internal;
                        else if ((access.visibility == protected_ && *second == private_) || (access.visibility == private_ && *second == protected_))
                            access.visibility = private_protected;
                        else report(msg::invalid_function_modifier);
                        co_await take();
                    }
                } else if (!access.friends.empty()) report(msg::friend_visibility);
                co_return access;
            }

            bool dispatch_modifier() const {
                if (current.kind != identifier) return false;
                const auto word = current.text(source);
                return word == "virtual" || word == "abstract" || word == "override" || word == "final";
            }

            parser_task<method_modifiers> parse_dispatch() {
                method_modifiers modifiers;
                while (dispatch_modifier()) {
                    const auto word = current.text(source);
                    auto& flag = word == "virtual" ? modifiers.virtual_ : word == "abstract" ? modifiers.abstract :
                        word == "override" ? modifiers.override_ : modifiers.final_;
                    if (flag) report(msg::invalid_function_modifier, syntax_diagnostic::correction::duplicate_modifier);
                    flag = true;
                    co_await take();
                }
                if ((modifiers.final_ && !modifiers.override_) || (modifiers.virtual_ && (modifiers.override_ || modifiers.abstract)) ||
                    (modifiers.abstract && modifiers.final_)) report(msg::invalid_function_modifier);
                co_return modifiers;
            }

            struct constructor_syntax {
                bool primary = false;
                std::optional<node_id> base_initializer{};
                std::vector<parameter> parameters;
                std::vector<syntax_node> initializers;
                std::size_t primary_fields = 0;
                std::size_t parameter_nodes = 0;
                struct step {
                    std::optional<std::size_t> field;
                    std::size_t first;
                    node_id last;
                };
                std::vector<step> steps;
                std::vector<std::pair<node_id, node_id>> calls;
            };

            struct custom_constructor {
                std::vector<syntax_node> nodes;
                std::vector<std::pair<node_id, node_id>> calls;
                std::size_t body_start = 0;
                std::optional<node_id> delegation;
                bool super = false;
                constructor_kind kind = constructor_kind::custom;
                special_member implementation = special_member::custom;
            };
            custom_constructor* parsing_constructor = nullptr;
            bool constructor_body = false;

            parser_task<parameter> parse_primary_parameter(native_type_declaration& decl);
            void publish_constructor(compilation_unit& unit, native_type_declaration& decl, source_span receiver_type, const constructor_syntax& constructor, const custom_constructor* custom = nullptr);
            node_id append_fragment(const std::vector<syntax_node>& nodes, std::size_t begin, std::size_t end);
            bool layout_modifier() const {
                return current.kind == identifier && (current.text(source) == "pack" || current.text(source) == "alignas");
            }
            parser_task<bool> starts_layout();
            parse_task parse_scalar();
            parser_task<decimal_bound> parse_bound();
            parser_task<contract_operand> parse_operand(std::span<const parameter> parameters, bool postcondition);
            parse_task parse_enum(compilation_unit& unit);
            parser_task<source_span> parse_path(message_id<0> expected, bool type_position = true, scalar_declaration* named = nullptr, bool cast = false);
            parser_task<source_span> parse_function_type(bool allow_grouped_pointer = false, source_span receiver = {});
            parser_task<bool> starts_binding_list(bool iteration = false);
            parse_task parse_lambda(std::size_t start, bool explicit_parameters = true, bool trailing = false);
            node_id defer_expression(source_span keyword, std::size_t first, node_id operand);
            bool in_constraint = false;
            bool condition_body = false;
            bool trailing_lambda() const {
                return !condition_body && current.kind == open_brace && !machine_body && machine_tokens.empty() && !in_constraint && !line_break_before_current();
            }
            parse_task parse_function(std::optional<external_declaration> external = std::nullopt, bool interface_member = false, source_span constructor_type = {}, bool generic_owner = false, const extension_block* extension = nullptr);
            enum class line_mode { statement, condition, parenthesized, template_argument, alias_argument, match_label };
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

            // After next_kind(), distinguish the first colon of :: from the
            // delimiter in a conditional expression.
            bool next_is_global() const {
                const auto& next = machine_tokens.empty() ? lookahead.front() : machine_tokens.front();
                return next.kind == colon && source.substr(next.offset).starts_with("::");
            }

            // A top-level val introduces storage unless the name starts with a receiver.
            parser_task<bool> starts_extension_property() {
                if (current.kind != val_keyword || (co_await next_kind()) != identifier) co_return false;
                const auto end = previous_end;
                const auto kind = previous_kind;
                const auto keyword = co_await take();
                const auto next = co_await next_kind();
                lookahead.push_front(current);
                current = keyword;
                previous_end = end;
                previous_kind = kind;
                co_return next == dot || next == less || next == open_bracket;
            }

            parser_task<bool> optional_invocation() {
                if (current.kind != question || (co_await next_kind()) != dot || !machine_tokens.empty()) co_return false;
                const auto end = previous_end;
                const auto kind = previous_kind;
                const auto saved = co_await take();
                const bool invocation = (co_await next_kind()) == open_parenthesis;
                lookahead.push_front(current);
                current = saved;
                previous_end = end;
                previous_kind = kind;
                co_return invocation;
            }

            enum class angle_context { call, concept_or_call, cast };
            parser_task<bool> starts_template_arguments(angle_context use);
            bool starts_cast_operand(const token& next) const {
                switch (next.kind) {
                    case identifier: return next.text(source) != "as" && next.text(source) != "is";
                    case number: case wide_number: case floating_number: case string_literal: case character_literal:
                    case true_keyword: case false_keyword: case open_parenthesis: case tilde: case unsafe_keyword:
                    case try_keyword: case noexcept_keyword: case return_keyword: case throw_keyword:
                    case break_keyword: case continue_keyword: case if_keyword: return true;
                    default: return false;
                }
            }

            parser_task<bool> cast_type_suffix() {
                if (current.kind != star && current.kind != question) co_return true;
                const auto kind = co_await next_kind();
                const auto& next = machine_tokens.empty() ? lookahead.front() : machine_tokens.front();
                const auto end = current.offset + current.length;
                if (source.substr(end, next.offset - end).find_first_of("\r\n") != std::string_view::npos) co_return true;
                if (current.kind == star && kind == identifier && (next.text(source) == "view" || next.text(source) == "volatile"))
                    co_return true;
                if (kind == colon) co_return current.kind == star && !next_is_global();
                if (current.kind == question && (kind == minus || kind == plus || kind == bang || kind == ampersand || kind == star))
                    co_return false;
                co_return !starts_cast_operand(next);
            }
            parser_task<bool> starts_layout_type();
            parser_task<bool> layout_type_only();
            enum class pattern_context { function, record, named_type, variant, other };
            parser_task<bool> starts_record_template_parameter();
            parser_task<template_pattern> parse_record_template_parameter();
            parser_task<template_pattern> parse_pattern();
            parser_task<std::vector<template_pattern>> parse_patterns(pattern_context context);
            // Resolve writes against the original location so that setters,
            // subscripts and ordinary variables all see the same target.
            std::pair<node_id, bool> assignment_target(node_id operand) {
                auto& nodes = output.tree.nodes;
                auto unwrap = [&](node_id inner) {
                    nodes[inner.index].unsafe_prefix |= nodes[operand.index].unsafe_prefix;
                    if (operand.index + 1 == nodes.size()) nodes.pop_back();
                    operand = inner;
                };
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[operand.index].value))
                    unwrap(group->expression);
                // Keep a conditional write, including its RHS, inside the chain.
                if (const auto* chain = std::get_if<unary_expression>(&nodes[operand.index].value); chain && chain->operation == safe_chain) {
                    unwrap(chain->operand);
                    return { operand, true };
                }
                return { operand, false };
            }
            node_id increment(std::size_t start, token operation, node_id operand, bool postfix) {
                const auto [location, safe] = assignment_target(operand);
                const auto one = add(previous_end, literal_expression{ std::uint64_t{1} });
                assignment_expression update{ location, operation.kind == plus ? plus_equals : minus_equals, one, { operation.offset, 2 } };
                update.postfix = postfix;
                update.increment = true;
                update.conditional_write = safe;
                update.compound_call = add(start, error_expression{});
                const auto result = add(start, std::move(update));
                return safe ? add(start, unary_expression{ safe_chain, result }) : result;
            }
            parser_task<bool> doubled_sign() {
                const auto sign = current.kind;
                co_return (sign == plus || sign == minus) && (co_await next_kind()) == sign &&
                    !lookahead.empty() && lookahead.front().offset == current.offset + 1;
            }
            parse_task parse_variable(line_mode mode, std::optional<source_span> defer_keyword = {});
            parse_task parse_defer_statement(line_mode mode, bool in_block);
            parse_task parse_reference_statement(line_mode mode, bool in_block);
            parser_task<bool> starts_mut_ref() {
                co_return current.kind == mut_keyword && (co_await next_kind()) == identifier &&
                    !lookahead.empty() && lookahead.front().text(source) == "ref";
            }
            parse_task parse_constant_statement(std::size_t start, line_mode mode);
            parse_task parse_local_constant(line_mode mode) {
                const auto keyword = co_await take();
                co_return co_await parse_constant_statement(keyword.offset, mode);
            }

            parse_task parse_statement(line_mode mode = line_mode::statement, bool in_block = false);
            parse_task parse_annotated_statement(line_mode mode, bool in_block);
            parser_task<bool> read_instruction(assembly_expression& code);
            parse_task parse_control_body();

            // Prove the complete block lies in this delivery before skipping
            // anything. Yields and inferred returns can change the signature.
            // A new declaration may be the recovery point for a missing brace.
            std::size_t indexed_block_tokens(bool declared_result) const {
                if (current.kind != open_brace) return 0;
                return std::visit([&](const auto& chunk) -> std::size_t {
                    if (current.offset < chunk.file_offset) return 0;
                    const auto offset = current.offset - chunk.file_offset;
                    const auto first = std::ranges::lower_bound(chunk.starts, offset);
                    if (first == chunk.starts.end() || *first != offset) return 0;
                    const auto begin = static_cast<std::size_t>(first - chunk.starts.begin());
                    std::size_t depth = 1;
                    for (auto i = begin + 1; i < chunk.kinds.size(); ++i) {
                        const auto kind = chunk.kinds[i];
                        if (has_lexical_error(kind) || kind == function_keyword || kind == extern_keyword || (!declared_result && kind == return_keyword)) return 0;
                        if (kind == identifier && source.substr(chunk.file_offset + chunk.starts[i], chunk.lengths[i]) == "yield") return 0;
                        if (kind == open_brace) ++depth;
                        if (kind == close_brace && --depth == 0) {
                            if (bodies.completion_offset && current.offset <= *bodies.completion_offset &&
                                *bodies.completion_offset <= chunk.file_offset + chunk.starts[i]) return 0;
                            return i - begin + 1;
                        }
                    }
                    return 0;
                }, cursor->input_chunk());
            }

            parse_task parse_block();
            parse_task parse_block_contents(std::size_t start, bool closure = false);
            parse_task parse_unsafe_statement(line_mode mode, bool in_block);
            struct output_binding {
                node_id storage;
                node_id argument;
                source_span name;
                token_kind keyword;
            };
            using output_bindings = std::vector<output_binding>;
            output_bindings* pending_outputs = nullptr;
            parse_task parse_output_argument();
            void append_output_names(block_statement& body, node_id condition, const output_bindings& outputs);
            parse_task parse_success_body(node_id condition, const output_bindings& outputs);
            parse_task parse_if(output_bindings* guard_outputs = nullptr);
            parser_task<bool> starts_match();
            parse_task parse_match(match_form form);
            node_id implicit_reference(source_span subject);
            parse_task parse_match_test(source_span subject);
            parser_task<bool> parse_match_arm(match_statement& selection, source_span subject);
            void add_case_receiver(source_span subject, source_span member, match_arm& arm) {
                unary_expression project{ dot, implicit_reference(subject), member };
                project.case_projection = true;
                const auto value = add(member.offset, project);
                variable_declaration receiver{ val_keyword, member, {}, value };
                receiver.match_receiver = true;
                receiver.explicit_alias = true;
                arm.bindings.push_back(add(member.offset, std::move(receiver)));
            }

            struct variant_pattern {
                token keyword, first, separator, member;
                std::vector<source_span> names;
            };
            parser_task<variant_pattern> parse_variant_pattern(token keyword);
            node_id variant_test(source_span subject, match_arm& arm, const variant_pattern& pattern);
            parse_task parse_condition_binding(token keyword, match_form form, line_mode mode);
            struct binding_pattern {
                source_span span{};
                source_span field{};
                std::vector<binding_pattern> children;
            };

            static bool starts_pattern(token_kind kind) { return kind == open_parenthesis || kind == open_bracket; }
            parser_task<bool> parse_pattern(binding_pattern& pattern, std::set<std::string_view>& names);
            void append_bindings(const binding_pattern& pattern, source_span subject, token_kind kind, std::vector<node_id>& statements);
            parser_task<bool> parse_binding(std::vector<node_id>& statements);
            parse_task parse_return_value(std::size_t start);
            parse_task parse_while();
            parse_task parse_do_while();
            struct iteration_binding {
                source_span element;
                const binding_pattern* fields = nullptr;
                std::vector<token>* labels = nullptr;
            };
            parse_task parse_for();
            token_read for_separator(message_id<0> message);
            enum class iteration_access { value, read, write, consume };
            parser_task<iteration_access> iteration_prefix(bool callback);
            parse_task parse_iteration(source_span keyword, iteration_binding binding, bool expand, source_span await_modifier, iteration_access access);
            parse_task iterator_loop(source_span keyword, iteration_binding binding, source_span await_modifier, iteration_access access, node_id input, bool callback);
            parse_task parse_iteration_body(iteration_binding binding);
            parse_task parse_range_iteration(source_span keyword, iteration_binding binding, node_id first);
            bool ends_transfer() const {
                switch (current.kind) {
                    case close_parenthesis: case close_brace: case close_bracket:
                    case comma: case semicolon: case end_of_file: case else_keyword: return true;
                    case colon: return !source.substr(current.offset).starts_with("::");
                    default: return false;
                }
            }
            parse_task parse_loop_jump();
            parse_task parse_return();
            parse_task parse_yield();
            parse_task parse_throw();
            enum class try_context { expression, statement, function_body };
            parse_task parse_try(line_mode mode, try_context context);
            parse_task parse_value_block();
            parse_task parse_expression_statement(line_mode mode, bool in_block);

            parse_task parse_expression(int minimum_precedence = assignment, line_mode mode = line_mode::statement, bool fallback_operand = false);
            parse_task parse_primary(line_mode mode);
            parse_task parse_name_or_call(line_mode mode);
            node_id member_receiver(std::size_t start, const qualified_name_expression& qualified, std::vector<qualified_name_expression>& prefixes);
            parser_task<std::vector<node_id>> parse_call_templates(bool allow_concept = false);
            parse_task parse_arguments(std::size_t start, call_expression call, bool allow_trailing = true);
            void mark_implicit_calls(const std::vector<std::pair<node_id, node_id>>& calls);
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

        // File-scope actions and declarations share prefixes. In particular,
        // "unsafe noexcept(f())" is an expression, "unsafe noexcept fun" isn't.
        parser_task<bool> parser::starts_modified_function() {
            const auto end = previous_end;
            const auto kind = previous_kind;
            std::vector<token> scanned;
            do {
                scanned.push_back(co_await take());
            } while (ambiguous_specifier());
            const bool function = starts_function(current.kind) || scanned.back().text(source) == "operator" || (co_await starts_extension_property());
            lookahead.push_front(current);
            lookahead.insert(lookahead.begin(), scanned.begin() + 1, scanned.end());
            current = scanned.front();
            previous_end = end;
            previous_kind = kind;
            co_return function;
        }

        parser_task<parser::annotation_group> parser::parse_annotations() {
            annotation_group entries;
            // Prefix expressions do not belong to the surrounding constructor,
            // function body or template. Resolve them once in the file scope.
            const auto calls = sibling_calls;
            sibling_calls = nullptr;
            while (current.kind == open_bracket) {
                co_await take();
                do {
                    const auto name = co_await parse_path(msg::annotation_name, false);
                    if (!name.length) break;
                    auto& fragment = entries.emplace_back();
                    output.tree.nodes.swap(fragment);
                    co_await parse_arguments(name.offset, call_expression{ name, {} }, false);
                    output.tree.nodes.swap(fragment);
                    if (current.kind != comma) break;
                    co_await take();
                } while (current.kind != end_of_file);
                co_await expect(close_bracket, msg::annotation_end);
            }
            sibling_calls = calls;
            co_return entries;
        }

        bool parser::take_primitive(annotation_group& annotations) {
            bool found = false;
            std::erase_if(annotations, [&](const auto& fragment) {
                const auto& call = std::get<call_expression>(fragment.back().value);
                if (call.name.text(source) != "primitive") return false;
                if (!call.arguments.empty())
                    output.syntax_diagnostics.push_back(output.diagnostic(call.name, msg::primitive_annotation));
                if (found) output.syntax_diagnostics.push_back(output.diagnostic(call.name, msg::annotation_duplicate));
                output.tree.primitive_annotations.push_back(call.name);
                found = true;
                return true;
            });
            return found;
        }

        void parser::take_shutup(annotation_group& annotations, source_span scope) {
            std::erase_if(annotations, [&](const auto& fragment) {
                const auto& call = std::get<call_expression>(fragment.back().value);
                if (call.name.text(source) != "shutup") return false;
                if (call.arguments.empty() || !call.labels.empty()) {
                    output.syntax_diagnostics.push_back(output.diagnostic(call.name, msg::shutup_arguments));
                    return true;
                }
                for (auto id : call.arguments) {
                    const auto& arg = fragment[id.index];
                    const auto* member = std::get_if<qualified_name_expression>(&arg.value);
                    if (!std::holds_alternative<name_expression>(arg.value) && !(member && member->contextual_enum())) {
                        output.syntax_diagnostics.push_back(output.diagnostic(arg.span, msg::shutup_arguments));
                        continue;
                    }
                    const auto spelling = member ? member->member.text(source) : arg.span.text(source);
                    std::string code(spelling);
                    std::ranges::replace(code, '_', '-');
                    const auto known = std::ranges::find(warning_codes, code);
                    if (known == std::end(warning_codes)) {
                        output.syntax_diagnostics.push_back(output.diagnostic(arg.span, msg::unknown_warning, spelling));
                        continue;
                    }
                    output.suppressed_warnings.push_back({scope, *known});
                }
                return true;
            });
        }

        void parser::attach_annotations(annotation_group& annotations, source_span subject, native_type_declaration* declaration) {
            for (auto& fragment : annotations) {
                const auto& call = std::get<call_expression>(fragment.back().value);
                if (call.name.text(source) == "shutup") {
                    output.syntax_diagnostics.push_back(output.diagnostic(call.name, msg::shutup_subject));
                    continue;
                }
                if (call.name.text(source) == "primitive") {
                    output.syntax_diagnostics.push_back(output.diagnostic(call.name, msg::primitive_annotation));
                    continue;
                }
                if (declaration && declaration->is_annotation && call.name.text(source) == "repeatable" && call.arguments.empty()) {
                    if (declaration->repeatable) output.syntax_diagnostics.push_back(output.diagnostic(call.name, msg::annotation_duplicate));
                    declaration->repeatable = true;
                    continue;
                }
                pending_annotations.emplace_back(subject, std::move(fragment));
            }
        }

        void parser::annotate_function(node_id member, annotation_group& annotations) {
            auto* fn = std::get_if<function_declaration>(&output.tree.nodes[member.index].value);
            if (!fn) {
                if (!annotations.empty()) report(msg::annotation_subject);
                return;
            }
            fn->primitive = take_primitive(annotations);
            take_shutup(annotations, output.tree[member].span);
            attach_annotations(annotations, fn->name);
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
                annotation_group annotations;
                if (current.kind == open_bracket) annotations = co_await parse_annotations();
                if (current.kind == namespace_keyword || current.kind == import_keyword) {
                    const bool primitive = current.kind == namespace_keyword && take_primitive(annotations);
                    if (!annotations.empty()) report(msg::annotation_subject);
                    const bool is_import = current.kind == import_keyword;
                    if (is_import ? !allow_import : !allow_namespace) report(msg::misplaced_directive);
                    allow_namespace = false;
                    const auto keyword = co_await take();
                    const auto name = co_await parse_path(msg::expected_namespace, false);
                    // The driver supplies the declarations behind header imports.
                    const bool objc = is_import && name.text(source) == "objc";
                    const bool angle_header = objc || (is_import && name.text(source) == "cpp");
                    const auto header_error = objc ? msg::objc_header_path : msg::cpp_header_path;
                    if (is_import && (angle_header || name.text(source) == "C") && current.kind == string_literal) {
                        if (current.text(source).front() != '"' || current.length <= 2 || current.has_escapes)
                            report(angle_header ? header_error : msg::c_header_path);
                        co_await take();
                        if (!angle_header && current.kind == identifier && current.text(source) == "link" && !line_break_before_current()) {
                            if (const auto library = co_await parse_link(); !library.empty()) unit.link_libraries.emplace_back(library);
                        }
                    } else if (angle_header && current.kind == less) {
                        const auto start = (co_await take()).offset + 1;
                        const auto end = source.find_first_of(">\r\n", start);
                        if (end == source.npos || source[end] != '>' || end == start) report(header_error);
                        while (current.kind != end_of_file && current.offset < end) co_await take();
                        if (current.kind == greater) co_await take();
                    }
                    if (const auto target = instruction_namespace(path_name(name.text(source))); target && !std::ranges::contains(instruction_sets, *target))
                        instruction_sets.push_back(*target);
                    publish_member(unit, add(keyword.offset, namespace_directive{ name, is_import, primitive }));
                    continue;
                }
                allow_namespace = allow_import = false;
                if (annotations.empty() && current.kind == identifier && machine::starts_declaration(source, current)) {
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
                if (current.kind == identifier && current.text(source) == "error_set" && (co_await next_kind()) == identifier) {
                    if (!annotations.empty()) report(msg::annotation_subject);
                    co_await take();
                    const auto name = span_of(co_await take());
                    error_set_declaration decl{ name, std::string(name.text(source)), {} };
                    co_await expect(equals, msg::expected_initializer);
                    for (;;) {
                        const auto member = co_await parse_path(msg::expected_variable_type, false);
                        if (member.length) decl.members.emplace_back(member, path_name(member.text(source)));
                        if (current.kind != token_kind::pipe) break;
                        co_await take();
                    }
                    output.tree.error_sets.push_back(std::move(decl));
                    require_separator();
                    continue;
                }
                if (annotations.empty() && current.kind == identifier && current.text(source) == "extension" && (co_await next_kind()) == identifier) {
                    co_await parse_extension(unit);
                    continue;
                }
                if (annotations.empty() && current.kind == identifier && current.text(source) == "concept" && (co_await next_kind()) == identifier) {
                    if (!lookahead.empty() && lookahead.front().text(source) == "interface") {
                        co_await take();
                        co_await parse_interface(unit, true);
                    } else co_await parse_concept();
                    continue;
                }
                if (current.kind == identifier && current.text(source) == "interface" && (co_await next_kind()) == identifier) {
                    const auto name = span_of(lookahead.front());
                    attach_annotations(annotations, name);
                    co_await parse_interface(unit, false);
                    continue;
                }
                if (current.kind == identifier && (current.text(source) == "distinct" || current.text(source) == "using") &&
                    (co_await next_kind()) == identifier) {
                    if (!annotations.empty()) report(msg::annotation_subject);
                    publish_member(unit, co_await parse_scalar());
                    continue;
                }
                const bool annotation = current.kind == identifier && current.text(source) == "annotation" && (co_await next_kind()) == struct_keyword;
                if (annotation) co_await take();
                if (current.kind == struct_keyword ||
                    (current.kind == identifier && (current.text(source) == "abstract" || current.text(source) == "final") &&
                     ((co_await next_kind()) == struct_keyword || (!lookahead.empty() && lookahead.front().text(source) == "class"))) ||
                    (current.kind == identifier && current.text(source) == "copy" && (co_await next_kind()) == struct_keyword) ||
                    (layout_modifier() && (co_await starts_layout())) ||
                    (current.kind == identifier && (current.text(source) == "class" || current.text(source) == "union") && (co_await next_kind()) == identifier)) {
                    const auto member = co_await parse_native_type(unit, annotation);
                    auto& declaration = std::get<native_type_declaration>(output.tree.nodes[member.index].value);
                    attach_annotations(annotations, declaration.name, &declaration);
                    publish_member(unit, member);
                    continue;
                }
                if (current.kind == enum_keyword) {
                    if (!annotations.empty() && (co_await next_kind()) == identifier) attach_annotations(annotations, span_of(lookahead.front()));
                    publish_member(unit, co_await parse_enum(unit));
                    continue;
                }
                const bool visibility = current.kind == identifier && (current.text(source) == "private" || current.text(source) == "public");
                const bool function = visibility || ambiguous_specifier() ? co_await starts_modified_function() : starts_function(current.kind) || (co_await starts_extension_property());
                if (function) {
                    const auto member = co_await parse_function();
                    annotate_function(member, annotations);
                    publish_member(unit, member);
                    continue;
                }
                if (current.kind != extern_keyword) {
                    // Top-level storage is already file-local. Accept an explicit
                    // private modifier even when the object has a native export.
                    if (visibility && current.text(source) == "private") {
                        const auto next = co_await next_kind();
                        if (next == val_keyword || next == var_keyword) co_await take();
                    }
                    const auto start = current.offset;
                    const auto member = co_await parse_statement();
                    if (!annotations.empty()) {
                        if (const auto* variable = std::get_if<variable_declaration>(&output.tree[member].value))
                            attach_annotations(annotations, variable->name);
                        else report(msg::annotation_subject);
                    }
                    publish_member(unit, member);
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
                    const auto member = co_await parse_function(external);
                    annotate_function(member, annotations);
                    publish_member(unit, member);
                    continue;
                }
                if (current.kind != open_brace) {
                    report(msg::expected_external_header);
                    continue;
                }

                if (!annotations.empty()) report(msg::annotation_subject);
                // A group shares its ABI. Publish each signature as soon as it is complete.
                co_await take();
                while (starts_function(current.kind) || current.kind == semicolon || current.kind == open_bracket) {
                    if (current.kind == semicolon) {
                        co_await take();
                        continue;
                    }
                    auto prefix = co_await parse_annotations();
                    const auto member = co_await parse_function(external);
                    annotate_function(member, prefix);
                    publish_member(unit, member);
                }
                co_await expect(close_brace, msg::expected_external_end);
            }
            for (const auto& [subject, fragment] : pending_annotations) {
                const node_id first{ output.tree.nodes.size() };
                const auto invocation = append_fragment(fragment, 0, fragment.size());
                output.tree.annotations.push_back({ subject, first, invocation });
            }
            previous_end = source.size();
            co_return add(0, std::move(unit));
        }

        parser_task<source_span> parser::parse_function_type(bool allow_grouped_pointer, source_span receiver) {
            const auto start = receiver.length ? receiver.offset : current.offset;
            function_type_syntax type{ {}, external_abi::c, {}, {}, receiver.length != 0 };
            if (type.receiver) type.parameters.push_back(receiver);
            bool grouped = !type.receiver && current.kind == open_parenthesis;
            if (current.kind == extern_keyword) {
                co_await take();
                type.abi = read_abi().abi;
                if (current.kind == string_literal) co_await take();
            }
            co_await expect(open_parenthesis, msg::function_type_parameters);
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
            if (grouped && type.parameters.size() == 1 &&
                function_type_spelling(path_name(type.parameters.front().text(source))) &&
                (current.kind == question || current.kind == coalesce)) {
                while (current.kind == question || current.kind == coalesce) co_await take();
                co_return source_span{ start, previous_end - start };
            }
            if (allow_grouped_pointer && grouped && current.kind != minus && type.parameters.size() == 1 &&
                pointer_spelling(path_name(type.parameters.front().text(source))))
                co_return type.parameters.front();
            if (current.kind == minus) {
                co_await take();
                if (current.kind != greater || current.offset != previous_end)
                    report(msg::function_type_arrow, syntax_diagnostic::expected_token{greater,
                        {previous_end, current.kind == greater && current.offset > previous_end ? current.offset - previous_end + 1 : 0}});
                if (current.kind == greater) co_await take();
            } else report(msg::function_type_arrow, syntax_diagnostic::correction::arrow);
            type.result = co_await parse_path(msg::expected_result_type);
            const source_span span{ start, previous_end > start ? previous_end - start : 0 };
            type.span = span;
            output.tree.function_types.push_back(std::move(type));
            co_return span;
        }

        parser_task<source_span> parser::parse_path(message_id<0> expected, bool type_position, scalar_declaration* named, bool cast) {
            const bool compound = type_position && (!named || named->kind != scalar_kind::distinct);
            if (compound && (current.kind == open_parenthesis || current.kind == extern_keyword))
                co_return co_await parse_function_type();
            auto reflects = [&] { return named && named->kind == scalar_kind::alias && current.kind == identifier && current.text(source) == "typeof"; };
            if (reflects() && (co_await next_kind()) == open_parenthesis) {
                const auto root = co_await parse_expression(assignment, line_mode::statement);
                named->reflected_operands.push_back(root);
                co_return output.tree[root].span;
            }
            const auto start = current.offset;
            auto qualifier = [&] {
                return current.kind == identifier && (current.text(source) == "view" || current.text(source) == "volatile");
            };
            if (compound) while (qualifier()) co_await take();
            const auto first = co_await expect(identifier, expected);
            if (!first.length) co_return span_of(first);
            const auto name = first.text(source);
            if (type_position && (name == "bitint" || name == "ubitint" || name == "bitfloat") && current.kind == open_parenthesis) {
                co_await take();
                for (int dimension = 0; ; ++dimension) {
                    if (reflects() && (co_await next_kind()) == open_parenthesis) {
                        const auto root = co_await parse_expression(assignment, line_mode::parenthesized);
                        named->reflected_operands.push_back(root);
                    } else if (current.kind == identifier && !active_patterns.empty()) co_await take();
                    else co_await expect(number, msg::integer_width);
                    if (!active_patterns.empty() && (current.kind == star || current.kind == plus || current.kind == minus ||
                        current.kind == slash || current.kind == percent)) {
                        co_await take();
                        if (current.kind == identifier) co_await take();
                        else co_await expect(number, msg::integer_width);
                    }
                    if (name != "bitfloat" || dimension != 0 || current.kind != comma) break;
                    co_await take();
                }
                co_await expect(close_parenthesis, msg::expected_parameters_end);
            }
            while (current.kind == dot) {
                if (compound && (co_await next_kind()) == open_parenthesis) break;
                co_await take();
                const auto part = co_await expect(identifier, msg::expected_member);
                if (!part.length) break;
            }
            if (compound || (named && !named->patterns.empty())) {
                // A comparison has no matching type argument list. Look ahead
                // before consuming '<', independently of horizontal spacing.
                if (current.kind == less && (!cast || (machine_tokens.empty() && (co_await starts_template_arguments(angle_context::cast))))) {
                    unsigned depth = 1;
                    co_await take();
                    while (depth && current.kind != end_of_file && current.kind != open_brace &&
                           current.kind != close_brace && current.kind != semicolon) {
                        if (reflects() && (co_await next_kind()) == open_parenthesis) {
                            const auto root = co_await parse_expression(assignment, line_mode::alias_argument);
                            named->reflected_operands.push_back(root);
                            continue;
                        }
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
                if (!compound) co_return source_span{ start, previous_end - start };
                bool extent = false;
                bool pointer = false;
                while (!cast || (!line_break_before_current() && (co_await cast_type_suffix()))) {
                    if (current.kind == star || (pointer && qualifier() && !line_break_before_current())) {
                        if (!named && current.kind == identifier && current.text(source) == "view" && (co_await next_kind()) == function_keyword) break;
                        pointer = true;
                        co_await take();
                        continue;
                    }
                    // A declaration may have no space between the last '*' and '='.
                    if (current.kind == star_equals && !cast) {
                        ++current.offset;
                        --current.length;
                        current.kind = equals;
                        previous_end = current.offset;
                        break;
                    }
                    pointer = false;
                    if (current.kind == question || current.kind == coalesce) {
                        co_await take();
                        continue;
                    }
                    if (current.kind != open_bracket) break;
                    // A new line can begin the next annotated member. Numeric
                    // extents and [] remain valid across a line break.
                    if (line_break_before_current() && (co_await next_kind()) == identifier &&
                        !std::ranges::any_of(active_patterns, [&](const auto& pattern) {
                            return pattern.value_parameter && pattern.spelling.text(source) == lookahead.front().text(source);
                        })) break;
                    if ((co_await next_kind()) == close_bracket) {
                        co_await take();
                        co_await take();
                        continue;
                    }
                    // A single extent belongs to the type. Only a range declares a named scalar.
                    if (extent) break;
                    extent = true;
                    const auto base_end = previous_end;
                    co_await take();
                    if (reflects() && (co_await next_kind()) == open_parenthesis) {
                        const auto root = co_await parse_expression(assignment, line_mode::parenthesized);
                        named->reflected_operands.push_back(root);
                        co_await expect(close_bracket, msg::expected_subscript_end);
                        continue;
                    }
                    if (named && !((current.kind == number || (current.kind == identifier && !named->patterns.empty())) && (co_await next_kind()) == close_bracket)) {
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
                if (current.kind == dot && (co_await next_kind()) == open_parenthesis) {
                    const source_span receiver{ start, previous_end - start };
                    co_await take();
                    co_return co_await parse_function_type(false, receiver);
                }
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
                if (member.length) output.syntax_diagnostics.push_back(output.diagnostic(span, msg::unknown_member, spelling, span.text(source)));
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
            const bool distinct = keyword.text(source) == "distinct";
            scalar_declaration decl{ span_of(name), {}, distinct ? scalar_kind::distinct : scalar_kind::alias, {}, {} };
            if (current.kind == less) decl.patterns = co_await parse_patterns(pattern_context::named_type);
            co_await expect(equals, msg::expected_initializer);
            active_patterns = decl.patterns;
            decl.base = co_await parse_path(msg::expected_variable_type, true, &decl);
            active_patterns = {};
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
            for (auto& index : fn.contracts.result_sources.parameters) ++index;
            if (fn.contracts.result_sources.condition) ++*fn.contracts.result_sources.condition;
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

        parser_task<parameter> parser::parse_primary_parameter(native_type_declaration& decl) {
            annotation_group annotations;
            if (current.kind == open_bracket) annotations = co_await parse_annotations();
            const auto permissions = co_await parse_access();
            const auto visibility = permissions.visibility;
            const bool writable = co_await starts_mut_ref();
            const bool mutable_field = current.kind == mut_keyword && (co_await next_kind()) == var_keyword;
            if (writable || mutable_field) co_await take();
            const auto kind = current.kind;
            const bool reference = current.kind == identifier && current.text(source) == "ref" && (co_await next_kind()) == identifier;
            if (decl.is_annotation && (kind != val_keyword || visibility.value_or(member_visibility::public_) != member_visibility::public_))
                report(msg::annotation_schema);
            const bool field = kind == val_keyword || kind == var_keyword || reference;
            if (field) co_await take();
            else if (visibility) report(msg::class_field);
            const auto name = co_await expect(identifier, msg::expected_parameter_name);
            co_await expect(colon, msg::expected_parameter_colon);
            const auto type = co_await parse_path(msg::expected_parameter_type);
            if (field) {
                if (reference && decl.is_class) report(msg::invalid_borrow);
                auto access = field_access::val;
                if (reference) access = writable ? field_access::mut_ref : field_access::ref;
                else if (kind == var_keyword && !read_only_pointer(path_name(type.text(source))))
                    access = mutable_field ? field_access::mut_var : field_access::var;
                decl.fields->push_back({ span_of(name), type, access, visibility.value_or(member_visibility::public_), {}, permissions.friends });
            }
            attach_annotations(annotations, span_of(name));
            parameter param{ span_of(name), type };
            if (field) param.primary_field = decl.fields->size() - 1;
            if (reference) {
                param.reference = true;
                param.borrow = writable ? borrow_kind::mut : borrow_kind::view;
            }
            if (current.kind == equals) {
                if (reference) report(msg::invalid_default_parameter);
                co_await take();
                const auto first = output.tree.nodes.size();
                param.default_value = co_await parse_expression(assignment, line_mode::parenthesized);
                param.default_nodes = param.default_value->index + 1 - first;
            }
            co_return param;
        }

        // Each fragment is a complete postorder subtree. Copy it once per
        // non-delegating constructor so locals and generic bindings stay separate.
        node_id parser::append_fragment(const std::vector<syntax_node>& nodes, std::size_t begin, std::size_t end) {
            const auto first = output.tree.nodes.size();
            for (std::size_t i = begin; i < end; ++i) {
                auto node = nodes[i];
                visit_children(node.value, [=](node_id& child) { child.index = first + child.index - begin; });
                output.tree.nodes.push_back(std::move(node));
            }
            return { first + end - begin - 1 };
        }

        // This information is needed before sizeof and generic arguments can
        // be resolved. Definite initialization itself is checked over the CFG.
        static void record_initializers(native_type_declaration& decl, const block_statement& body, std::span<const syntax_node> nodes, std::span<const parameter> parameters, std::string_view source) {
            if (decl.fields->size() < 2) return;
            using step = initialization_step;
            using enum initialization_step::kind;
            std::unordered_map<std::string_view, std::size_t> fields;
            for (const auto& field : *decl.fields) fields.emplace(field.name.text(source), fields.size());
            std::set<std::string_view> locals;
            for (const auto& param : parameters) locals.insert(param.name.text(source));

            std::vector<step> order;
            std::vector<std::variant<node_id, step>> pending;
            for (auto i = body.statements.rbegin(); i != body.statements.rend(); ++i) pending.emplace_back(*i);
            auto choice = [&](node_id first, std::optional<node_id> other) {
                pending.emplace_back(step{ join });
                if (other) pending.emplace_back(*other);
                pending.emplace_back(step{ alternative });
                pending.emplace_back(first);
                pending.emplace_back(step{ branch });
            };
            while (!pending.empty()) {
                auto next = pending.back();
                pending.pop_back();
                if (const auto* action = std::get_if<step>(&next)) {
                    order.push_back(*action);
                    continue;
                }
                const auto& syntax = nodes[std::get<node_id>(next).index].value;
                if (const auto* condition = std::get_if<if_statement>(&syntax)) {
                    choice(condition->then_branch, condition->else_branch);
                    pending.emplace_back(condition->condition);
                } else if (const auto* match = std::get_if<match_statement>(&syntax)) {
                    pending.emplace_back(step{ join });
                    if (match->fallback) pending.emplace_back(*match->fallback);
                    for (auto arm = match->arms.rbegin(); arm != match->arms.rend(); ++arm) {
                        if (arm != match->arms.rbegin() || !match->has_total_arm() || match->fallback) pending.emplace_back(step{ alternative });
                        pending.emplace_back(arm->body);
                        if (arm->guard) pending.emplace_back(*arm->guard);
                        for (auto test = arm->tests.rbegin(); test != arm->tests.rend(); ++test) pending.emplace_back(*test);
                    }
                    pending.emplace_back(step{ branch });
                    if (match->subject) pending.emplace_back(*match->subject);
                } else if (const auto* attempt = std::get_if<try_expression>(&syntax)) {
                    // A handler can start after any successfully constructed
                    // prefix. Include the empty prefix when comparing orders.
                    pending.emplace_back(step{ join });
                    if (attempt->kind == try_kind::optional) pending.emplace_back(step{ alternative });
                    for (auto arm = attempt->handlers.rbegin(); arm != attempt->handlers.rend(); ++arm) {
                        pending.emplace_back(arm->body);
                        if (arm->guard) pending.emplace_back(*arm->guard);
                        pending.emplace_back(step{ alternative });
                    }
                    pending.emplace_back(attempt->body);
                    pending.emplace_back(step{ branch });
                } else if (const auto* loop = std::get_if<for_statement>(&syntax)) {
                    pending.emplace_back(step{ join });
                    pending.emplace_back(step{ alternative });
                    pending.emplace_back(loop->update);
                    pending.emplace_back(loop->body);
                    pending.emplace_back(step{ branch });
                    pending.emplace_back(loop->condition);
                    pending.emplace_back(loop->initializer);
                } else if (const auto* loop = std::get_if<while_statement>(&syntax)) {
                    choice(loop->body, {});
                    pending.emplace_back(loop->condition);
                } else if (const auto* binary = std::get_if<binary_expression>(&syntax);
                           binary && (binary->operation == double_ampersand || binary->operation == double_pipe || binary->operation == coalesce)) {
                    choice(binary->right, {});
                    pending.emplace_back(binary->left);
                } else if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                    if (assignment->operation == equals) {
                        const auto& target = nodes[assignment->target.index];
                        std::string_view name;
                        bool ambiguous = false;
                        if (const auto* path = std::get_if<qualified_name_expression>(&target.value)) {
                            if (!path->qualifier.length || path->qualifier.text(source) == "this") name = path->member.text(source);
                        } else if (const auto* access = std::get_if<unary_expression>(&target.value); access && access->operation == dot) {
                            if (nodes[access->operand.index].span.text(source) == "this") name = access->operator_span.text(source);
                        } else if (std::holds_alternative<name_expression>(target.value)) {
                            name = target.span.text(source);
                            ambiguous = locals.contains(name);
                        }
                        if (auto field = fields.find(name); field != fields.end()) {
                            // A shadowed name may select a local in this scope.
                            if (ambiguous) pending.emplace_back(step{ join });
                            if (ambiguous) pending.emplace_back(step{ alternative });
                            pending.emplace_back(step{ write, field->second });
                            if (ambiguous) pending.emplace_back(step{ branch });
                        }
                    }
                    pending.emplace_back(assignment->value);
                } else if (!std::holds_alternative<lambda_expression>(syntax) && !std::holds_alternative<unevaluated_expression>(syntax)) {
                    if (const auto* local = std::get_if<variable_declaration>(&syntax); local && !local->constructing)
                        locals.insert(local->name.text(source));
                    const auto first = pending.size();
                    auto copy = syntax;
                    visit_children(copy, [&](node_id& child) { pending.emplace_back(child); });
                    std::reverse(pending.begin() + first, pending.end());
                }
            }
            if (!order.empty() && !std::ranges::contains(decl.field_initializers, order)) decl.field_initializers.push_back(std::move(order));
        }

        void parser::publish_constructor(compilation_unit& unit, native_type_declaration& decl, source_span receiver_type, const constructor_syntax& plan, const custom_constructor* custom) {
            auto& fields = *decl.fields;
            const auto start = decl.name.offset;
            const auto first = output.tree.nodes.size();
            function_declaration fn{ decl.name, plan.parameters, receiver_type, node_id{} };
            fn.owner = decl.name;
            fn.patterns = decl.patterns;
            fn.is_static = true;
            fn.constructor = plan.primary ? constructor_kind::primary : constructor_kind::field_defaults;
            const bool has_init = std::ranges::any_of(plan.steps, [](const auto& step) { return !step.field; });
            const bool aggregate = !custom && !plan.primary && !has_init;
            auto& parameters = fn.parameters;
            if (custom) {
                fn = std::get<function_declaration>(custom->nodes.back().value);
                if (custom->body_start) append_fragment(custom->nodes, 0, custom->body_start);
            } else if (aggregate) {
                const auto offset = plan.base_initializer ? plan.base_initializer->index + 1 : 0;
                if (plan.initializers.size() > offset) append_fragment(plan.initializers, offset, plan.initializers.size());
                parameters.resize(fields.size());
                for (std::size_t i = 0; i < fields.size(); ++i) {
                    parameters[i].name = fields[i].name;
                    parameters[i].type = fields[i].type;
                    parameters[i].primary_field = i;
                    if (reference_field(fields[i].access)) {
                        parameters[i].reference = true;
                        parameters[i].borrow = fields[i].access == field_access::mut_ref ? borrow_kind::mut : borrow_kind::view;
                    }
                }
                for (const auto& step : plan.steps) {
                    auto& param = parameters[*step.field];
                    param.default_value = node_id{ step.last.index - offset };
                    param.default_nodes = step.last.index + 1 - step.first;
                    fields[*step.field].initializer = node_id{ first + step.last.index - offset };
                }
            } else if (plan.parameter_nodes) append_fragment(plan.initializers, 0, plan.parameter_nodes);
            for (auto& param : parameters)
                if (param.default_value) param.default_value->index += first;

            block_statement body;
            auto finish = [&](node_id value, bool complete) {
                body.statements.push_back(add(start, return_statement{ value, complete }));
                fn.implementation = add(start, std::move(body));
                publish_member(unit, add(start, std::move(fn)));
            };
            call_expression assemble{ decl.name, {} };
            assemble.assemble_fields = true;
            if (aggregate && !plan.base_initializer) {
                if (fields.size() > 1) {
                    auto& order = decl.field_initializers.emplace_back();
                    for (std::size_t i = 0; i < fields.size(); ++i) order.push_back({ initialization_step::kind::write, i });
                }
                for (const auto& field : fields) {
                    assemble.arguments.push_back(implicit_reference(field.name));
                    output.tree.nodes.back().ref_prefix = reference_field(field.access);
                }
                finish(add(start, std::move(assemble)), false);
                return;
            }
            if (!custom && !plan.primary) fn.constructor = aggregate ? constructor_kind::inherited_fields : constructor_kind::primary;
            const bool delegated = custom && custom->delegation && !custom->super;
            assemble.uninitialized = true;
            auto storage = delegated ? node_id{ first + custom->delegation->index } : add(start, std::move(assemble));
            variable_declaration receiver{ var_keyword, decl.name, receiver_type, storage };
            receiver.constructing = true;
            body.statements.push_back(add(start, std::move(receiver)));
            auto initialize = [&](std::size_t index, auto value) {
                const auto field = fields[index].name;
                const auto target = add(field.offset, qualified_name_expression{ {}, field.offset, field, false, {}, true });
                output.tree.nodes.back().span = field;
                const auto initial = value();
                if (reference_field(fields[index].access)) output.tree.nodes[initial.index].ref_prefix = true;
                const auto assign = add(field.offset, assignment_expression{ target, equals, initial, field });
                body.statements.push_back(add(field.offset, expression_statement{ assign }));
                return initial;
            };
            if (!delegated) {
                if (custom && custom->super && custom->delegation) {
                    const node_id base{ first + custom->delegation->index };
                    body.statements.push_back(add(start, expression_statement{ base }));
                } else if (plan.base_initializer) {
                    const auto base = append_fragment(plan.initializers, plan.parameter_nodes, plan.base_initializer->index + 1);
                    body.statements.push_back(add(start, expression_statement{ base }));
                }
                if (!custom) {
                    const auto count = aggregate ? fields.size() : plan.primary_fields;
                    for (std::size_t i = 0; i < count; ++i)
                        initialize(i, [&] { return implicit_reference(fields[i].name); });
                }
                if (!aggregate) for (const auto& step : plan.steps) {
                    auto append = [&] { return append_fragment(plan.initializers, step.first, step.last.index + 1); };
                    if (step.field) fields[*step.field].initializer = initialize(*step.field, append);
                    else body.statements.push_back(append());
                }
            }
            if (custom) body.statements.push_back(append_fragment(custom->nodes, custom->body_start, custom->nodes.size() - 1));
            if (!delegated) record_initializers(decl, body, output.tree.nodes, parameters, source);
            finish(implicit_reference({ start, 0 }), !delegated);
        }

        parser_task<bool> parser::parse_accessors(compilation_unit& unit, native_type_declaration& decl, source_span receiver_type, bool initialized) {
            auto& fields = *decl.fields;
            const auto& member = fields.back();
            const auto name = member.name;
            property_declaration property{ member, {}, {}, member.visibility, initialized };
            const bool writable = member.access != field_access::val;
            auto publish = [&](bool getter, source_span parameter_name, node_id body, bool automatic = false) {
                if (automatic) output.tree.nodes[body.index].span = { name.offset, 0 };
                function_declaration fn{ name, {}, {}, body };
                fn.accessor_name = std::string(getter ? "$get$" : "$set$") + std::string(name.text(source));
                fn.owner = decl.name;
                fn.visibility = getter ? member.visibility : property.setter_visibility;
                fn.friends = member.friends;
                fn.receiver_access = getter || member.access == field_access::mut_var ? borrow_kind::view : borrow_kind::mut;
                if (getter) {
                    if (member.type.length) fn.return_type = member.type;
                    else fn.deduce_result = true;
                } else fn.parameters.push_back(parameter{ parameter_name, member.type });
                insert_receiver(fn, receiver_type, decl.is_class);
                fn.patterns = decl.patterns;
                if (!decl.patterns.empty()) fn.parameters.front().receiver_type = applied_type_name(decl.name, decl.patterns, source);
                publish_member(unit, add(name.offset, std::move(fn)));
            };
            bool custom_setter = false;
            while (current.kind == identifier) {
                // A constructor can immediately follow a field, including in
                // a collection whose type name is also an accessor keyword.
                if (current.text(source) == decl.name.text(source) && (co_await next_kind()) == open_parenthesis) break;
                const bool restricted = visibility_prefix() && (co_await next_kind()) == identifier && lookahead.front().text(source) == "set";
                if (restricted) {
                    const auto visibility = *visibility_prefix();
                    if (visibility == member_visibility::public_ || member.visibility == member_visibility::private_ ||
                        (member.visibility != member_visibility::public_ && visibility != member_visibility::private_))
                        report(msg::invalid_property);
                    property.setter_visibility = visibility;
                    co_await take();
                }
                const bool getter = current.text(source) == "get";
                if (!getter && current.text(source) != "set") break;
                auto& marker = getter ? property.getter : property.setter;
                if (marker.length || (!getter && !writable) || decl.is_union || reference_field(member.access))
                    report(msg::invalid_property);
                marker = span_of(co_await take());
                source_span parameter_name{ marker.offset, 0 };
                if (current.kind == open_parenthesis) {
                    co_await take();
                    if (!getter) parameter_name = span_of(co_await expect(identifier, msg::expected_parameter_name));
                    co_await expect(close_parenthesis, msg::expected_parameters_end);
                } else if (restricted && current.kind != equals && current.kind != open_brace) continue;

                active_property = parameter_name.text(source) == "field" ? nullptr : &property;
                node_id body{};
                if (current.kind == equals) {
                    co_await take();
                    node_id statement{};
                    if (getter) statement = co_await parse_return_value(marker.offset);
                    else {
                        const auto value = co_await parse_expression(assignment, line_mode::statement);
                        statement = add(marker.offset, expression_statement{ value, false, true });
                    }
                    body = add(marker.offset, block_statement{ { statement } });
                } else body = co_await parse_block();
                active_property = nullptr;
                publish(getter, parameter_name, body);
                custom_setter |= !getter;
                while (current.kind == semicolon) co_await take();
            }
            if (!property.getter.length && !property.setter.length) co_return false;

            // Automatic accessors use the same call and visibility checks as written bodies.
            auto backing = [&] {
                property.stored = true;
                const auto id = add(name.offset, qualified_name_expression{ {}, name.offset, name, false, {}, true });
                output.tree.nodes[id.index].span = name;
                return id;
            };
            if (!property.getter.length) {
                const auto statement = add(name.offset, return_statement{ backing() });
                publish(true, {}, add(name.offset, block_statement{ { statement } }), true);
            }
            if (writable && !custom_setter) {
                const auto target = backing();
                const auto value = add(name.offset, name_expression{});
                output.tree.nodes[value.index].span = name;
                const auto assign = add(name.offset, assignment_expression{ target, equals, value, name });
                const auto statement = add(name.offset, expression_statement{ assign });
                publish(false, name, add(name.offset, block_statement{ { statement } }), true);
            }
            if (!member.type.length && !initialized && (property.stored || writable))
                output.syntax_diagnostics.push_back(output.diagnostic(name, msg::invalid_property));
            if (!property.stored) fields.pop_back();
            decl.properties.push_back(std::move(property));
            co_return true;
        }

        parse_task parser::parse_native_type(compilation_unit& unit, bool annotation) {
            const auto start = current.offset;
            native_type_declaration decl{};
            std::vector<syntax_node> mapping_positions;
            if (current.kind == identifier && (current.text(source) == "abstract" || current.text(source) == "final")) {
                decl.abstract = current.text(source) == "abstract";
                decl.final_ = !decl.abstract;
                co_await take();
            }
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
            decl.is_annotation = annotation;
            if (annotation && current.kind != open_parenthesis) report(msg::annotation_schema);
            decl.is_class = keyword.text(source) == "class";
            decl.is_union = keyword.text(source) == "union";
            if ((decl.is_union || decl.alignment || decl.packing) && (decl.is_class || current.kind != open_brace))
                report(msg::native_modifier);
            if (current.kind == open_brace || current.kind == less || current.kind == colon ||
                (!decl.is_union && current.kind == open_parenthesis)) {
                if (current.kind == less) {
                    decl.patterns = co_await parse_patterns(pattern_context::record);
                    active_patterns = decl.patterns;
                }
                auto& fields = decl.fields.emplace();
                const source_span receiver_type{ name.offset, previous_end - name.offset };
                const auto applied = applied_type_name(decl.name, decl.patterns, source);
                constructor_syntax construction;
                if (!decl.is_union && current.kind == open_parenthesis) {
                    construction.primary = true;
                    co_await take();
                    output.tree.nodes.swap(construction.initializers);
                    while (current.kind != close_parenthesis && current.kind != end_of_file) {
                        construction.parameters.push_back(co_await parse_primary_parameter(decl));
                        if (current.kind != comma) break;
                        co_await take();
                    }
                    output.tree.nodes.swap(construction.initializers);
                    construction.primary_fields = fields.size();
                    construction.parameter_nodes = construction.initializers.size();
                    co_await expect(close_parenthesis, msg::expected_parameters_end);
                }
                if (annotation && (current.kind == colon || current.kind == open_brace)) report(msg::annotation_schema);
                if (current.kind == colon) {
                    do {
                        co_await take();
                        const auto base = co_await parse_path(msg::expected_native_name);
                        decl.interfaces.push_back(base);
                        if (current.kind == open_parenthesis) {
                            if (decl.initialized_base) report(msg::multiple_bases);
                            decl.initialized_base = base;
                            output.tree.nodes.swap(construction.initializers);
                            call_expression invocation{ base, {} };
                            invocation.base_init = true;
                            invocation.delegation = true;
                            construction.base_initializer = co_await parse_arguments(base.offset, std::move(invocation), false);
                            output.tree.nodes.swap(construction.initializers);
                        }
                    } while (current.kind == comma);
                }
                std::vector<std::pair<node_id, node_id>> calls;
                std::vector<custom_constructor> constructors;
                struct method_info { std::string_view name; bool is_static; };
                std::vector<method_info> methods;
                auto starts_method = [&] {
                    return starts_function(current.kind) || current.kind == tilde || (current.kind == identifier &&
                        (current.text(source) == "view" || current.text(source) == "constant_time" ||
                         current.text(source) == "explicit" || current.text(source) == "operator" || current.text(source) == "init" || current.text(source) == name.text(source)));
                };
                const bool has_body = current.kind == open_brace || (!construction.primary && !decl.initialized_base);
                if (has_body) co_await expect(open_brace, msg::expected_block);
                while (has_body && current.kind != close_brace && current.kind != end_of_file) {
                    annotation_group annotations;
                    if (current.kind == open_bracket) annotations = co_await parse_annotations();
                    const auto permissions = co_await parse_access();
                    const auto visibility = permissions.visibility.value_or(member_visibility::public_);
                    const auto modifiers = co_await parse_dispatch();
                    if (current.kind == identifier && current.text(source) == "init" && (co_await next_kind()) == open_brace) {
                        if (!annotations.empty()) report(msg::annotation_subject);
                        if (permissions.visibility || modifiers.dispatch() || decl.is_union) report(msg::invalid_function_modifier);
                        co_await take();
                        output.tree.nodes.swap(construction.initializers);
                        sibling_calls = &construction.calls;
                        const auto begin = output.tree.nodes.size();
                        constructor_body = true;
                        const auto block = co_await parse_block();
                        constructor_body = false;
                        construction.steps.push_back({ {}, begin, block });
                        sibling_calls = nullptr;
                        output.tree.nodes.swap(construction.initializers);
                        while (current.kind == semicolon) co_await take();
                        continue;
                    }
                    const bool explicit_copy = current.kind == identifier && current.text(source) == "explicit" &&
                        (co_await next_kind()) == identifier && lookahead.front().text(source) == name.text(source);
                    if (explicit_copy) co_await take();
                    if (current.kind == identifier && current.text(source) == name.text(source)) {
                        if (decl.is_union) report(msg::union_fields);
                        custom_constructor custom;
                        parsing_constructor = &custom;
                        sibling_calls = &custom.calls;
                        output.tree.nodes.swap(custom.nodes);
                        const auto method = co_await parse_function({}, false, receiver_type);
                        output.tree.nodes.swap(custom.nodes);
                        sibling_calls = nullptr;
                        parsing_constructor = nullptr;
                        if (custom.super) {
                            if (construction.base_initializer) report(msg::multiple_bases);
                            decl.initialized_base = source_span{};
                        }
                        auto& fn = std::get<function_declaration>(custom.nodes[method.index].value);
                        take_shutup(annotations, custom.nodes[method.index].span);
                        attach_annotations(annotations, fn.name);
                        fn.owner = decl.name;
                        fn.visibility = visibility;
                        fn.friends = permissions.friends;
                        fn.patterns.insert(fn.patterns.begin(), decl.patterns.begin(), decl.patterns.end());
                        active_patterns = decl.patterns;
                        const bool copy = custom.kind == constructor_kind::copy;
                        const bool move = custom.kind == constructor_kind::move;
                        if (copy || move) {
                            if (fn.parameters.size() != 1 || (fn.parameters.front().type.text(source) != name.text(source) &&
                                path_name(fn.parameters.front().type.text(source)) != applied))
                                output.syntax_diagnostics.push_back(output.diagnostic(fn.name, msg::invalid_special_member));
                            auto& operation = copy ? decl.copy : decl.move;
                            if (operation != special_member::implicit) output.syntax_diagnostics.push_back(output.diagnostic(fn.name, msg::duplicate_declaration, name.text(source)));
                            operation = custom.implementation;
                            if (visibility != member_visibility::public_)
                                decl.lifetime_permissions.push_back({ copy ? lifetime_operation::copy : lifetime_operation::move, visibility, permissions.friends });
                            if (copy) decl.explicit_copy = explicit_copy;
                            if (move) fn.declared_noexcept = true;
                        } else {
                            if (explicit_copy || custom.implementation != special_member::custom) report(msg::invalid_special_member);
                            if (construction.primary && (!custom.delegation || custom.super))
                                output.syntax_diagnostics.push_back(output.diagnostic(fn.name, msg::primary_delegate));
                            if (custom.delegation && !custom.super) fn.constructor = constructor_kind::secondary;
                        }
                        if (custom.implementation == special_member::custom) constructors.push_back(std::move(custom));
                        while (current.kind == semicolon) co_await take();
                        continue;
                    }
                    const bool mutable_reference = co_await starts_mut_ref();
                    if (starts_method() || (current.kind == mut_keyword && !mutable_reference && (co_await next_kind()) != var_keyword)) {
                        if (decl.is_union) report(msg::union_fields);
                        sibling_calls = &calls;
                        auto method = co_await parse_function({}, modifiers.abstract, {}, !decl.patterns.empty());
                        sibling_calls = nullptr;
                        if (modifiers.abstract) {
                            auto abstract = std::get<function_declaration>(output.tree.nodes[method.index].value);
                            if (!decl.abstract || abstract.body()) report(msg::invalid_function_modifier);
                            output.tree.nodes[method.index].value = block_statement{};
                            abstract.implementation = method;
                            abstract.dynamic_dispatch = true;
                            method = add(abstract.name.offset, std::move(abstract));
                        }
                        auto& fn = std::get<function_declaration>(output.tree.nodes[method.index].value);
                        take_shutup(annotations, output.tree[method].span);
                        attach_annotations(annotations, fn.name);
                        fn.modifiers = modifiers;
                        if (modifiers.dispatch()) {
                            decl.polymorphic |= !modifiers.override_ || modifiers.abstract || decl.interfaces.empty();
                            if (!fn.patterns.empty())
                                output.syntax_diagnostics.push_back(output.diagnostic(fn.name, msg::virtual_template));
                            if (fn.destructor || fn.is_static) report(msg::invalid_function_modifier);
                        }
                        if (fn.destructor) {
                            if (fn.name.text(source) != name.text(source) || fn.is_static || !fn.parameters.empty() || !fn.patterns.empty() ||
                                fn.return_type || fn.deduce_result || fn.evaluation != evaluation_policy::ordinary || fn.unsafe_call || fn.naked ||
                                fn.contracts.noreturn || fn.contracts.constrains_inputs() || fn.constraint || decl.has_destructor)
                                output.syntax_diagnostics.push_back(output.diagnostic(fn.name, msg::invalid_destructor));
                            decl.has_destructor = true;
                            if (visibility != member_visibility::public_)
                                decl.lifetime_permissions.push_back({ lifetime_operation::destroy, visibility, permissions.friends });
                            fn.declared_noexcept = true;
                        } else if (fn.overloaded_operator != bad_token) {
                            const auto op = fn.overloaded_operator;
                            const bool receiver = op == index_get || op == index_set || op == call_operator || op == await_expression;
                            const bool supplied = !fn.parameters.empty() &&
                                path_name(fn.parameters.front().type.text(source)) == applied;
                            fn.is_static |= !receiver || supplied;
                            if (modifiers.dispatch()) report(msg::invalid_function_modifier);
                        } else methods.emplace_back(fn.name.text(source), fn.is_static);
                        fn.owner = decl.name;
                        fn.visibility = visibility;
                        fn.friends = permissions.friends;
                        if (fn.has_receiver()) {
                            insert_receiver(fn, receiver_type, decl.is_class);
                            if (!decl.patterns.empty()) fn.parameters.front().receiver_type = applied;
                        }
                        fn.patterns.insert(fn.patterns.begin(), decl.patterns.begin(), decl.patterns.end());
                        active_patterns = decl.patterns;
                        publish_member(unit, method);
                        while (current.kind == semicolon) co_await take();
                        continue;
                    }
                    auto access = field_access::val;
                    if (mutable_reference || (current.kind == identifier && current.text(source) == "ref")) {
                        if (decl.is_class || decl.is_union) report(msg::invalid_borrow);
                        if (mutable_reference) co_await take();
                        co_await take();
                        access = mutable_reference ? field_access::mut_ref : field_access::ref;
                    } else if (current.kind == mut_keyword) {
                        co_await take();
                        if (current.kind != var_keyword) report(msg::mut_field);
                        access = field_access::mut_var;
                    } else if (current.kind == var_keyword) {
                        access = field_access::var;
                    }
                    if (decl.is_union && access != field_access::var) report(msg::union_fields);
                    if (current.kind == var_keyword || current.kind == val_keyword) co_await take();
                    else if (access != field_access::mut_var && !reference_field(access)) report(msg::class_field);
                    const auto field = co_await expect(identifier, msg::expected_variable_name);
                    attach_annotations(annotations, span_of(field));
                    source_span type{ field.offset, 0 };
                    if (current.kind != equals && current.text(source) != "at" && current.text(source) != "get") {
                        co_await expect(colon, msg::expected_parameter_colon);
                        type = co_await parse_path(msg::expected_variable_type);
                    }
                    if (current.kind == identifier && current.text(source) == "at") {
                        if (reference_field(access) || decl.is_union || decl.is_interface || decl.is_annotation) report(msg::invalid_field_mapping);
                        const auto at = span_of(co_await take());
                        const auto backing = co_await expect(identifier, msg::expected_variable_name);
                        mapped_field_declaration mapping{ { span_of(field), type, access, visibility, {}, permissions.friends }, at, span_of(backing), span_of(backing), {} };
                        // Keep positions separate from method and constructor bodies.
                        output.tree.nodes.swap(mapping_positions);
                        while (current.kind == dot || (current.kind == open_bracket && !line_break_before_current())) {
                            if ((co_await take()).kind == dot) {
                                mapping.selectors.emplace_back(span_of(co_await expect(identifier, msg::expected_member)));
                                continue;
                            }
                            const auto first = co_await parse_expression(assignment, line_mode::parenthesized);
                            std::optional<node_id> last;
                            const bool inclusive = current.kind == range_closed;
                            if (inclusive || current.kind == range_until) {
                                co_await take();
                                last = co_await parse_expression(assignment, line_mode::parenthesized);
                            }
                            co_await expect(close_bracket, msg::expected_bit_end);
                            mapping.selectors.emplace_back(mapping_index{ first, last, inclusive });
                        }
                        output.tree.nodes.swap(mapping_positions);
                        if (backing.length) mapping.path.length = previous_end - backing.offset;
                        decl.mapped_fields.push_back(std::move(mapping));
                        if (current.kind == comma || current.kind == semicolon) co_await take();
                        continue;
                    }
                    if (read_only_pointer(path_name(type.text(source)))) {
                        if (decl.is_union) report(msg::union_fields);
                        access = field_access::val;
                    }
                    fields.push_back({ span_of(field), type, access, visibility, {}, permissions.friends });
                    const bool initialized = current.kind == equals;
                    if (initialized) {
                        if (decl.is_union) report(msg::union_fields);
                        co_await take();
                        output.tree.nodes.swap(construction.initializers);
                        sibling_calls = &construction.calls;
                        const auto first = output.tree.nodes.size();
                        const auto value = co_await parse_expression(assignment, line_mode::statement);
                        construction.steps.push_back({ fields.size() - 1, first, value });
                        sibling_calls = nullptr;
                        output.tree.nodes.swap(construction.initializers);
                    }
                    if (current.text(source) == "get" || current.text(source) == "set" || visibility_prefix()) {
                        sibling_calls = &calls;
                        const bool property = co_await parse_accessors(unit, decl, receiver_type, initialized);
                        sibling_calls = nullptr;
                        if (property) {
                            while (current.kind == comma || current.kind == semicolon) co_await take();
                            continue;
                        }
                    }
                    if (current.kind == comma || current.kind == semicolon) co_await take();
                    else if (current.kind != open_bracket && current.kind != val_keyword && current.kind != var_keyword && current.kind != mut_keyword &&
                             !starts_method() && !visibility_prefix() && !dispatch_modifier() && current.text(source) != "ref" && current.text(source) != "friend") break;
                }
                auto resolve_methods = [&](auto& nodes, const auto& pending) {
                    for (const auto& [call, receiver] : pending) {
                        auto& invocation = std::get<call_expression>(nodes[call.index].value);
                        const auto method = std::ranges::find(methods, invocation.name.text(source), &method_info::name);
                        if (method == methods.end()) {
                            // A field can hold a callback. Resolve unqualified
                            // calls after local names and imports are known.
                            const auto name = invocation.name.text(source);
                            if (!decl.interfaces.empty() || std::ranges::any_of(fields, [&](const auto& field) { return field.name.text(source) == name; })) {
                                nodes[receiver.index].value = name_expression{};
                                invocation.implicit_receiver = receiver;
                            }
                            continue;
                        }
                        if (method->is_static) {
                            invocation.static_owner = decl.name;
                            continue;
                        }
                        nodes[receiver.index].value = name_expression{};
                        invocation.arguments.insert(invocation.arguments.begin(), receiver);
                        invocation.method = true;
                    }
                };
                resolve_methods(output.tree.nodes, calls);
                resolve_methods(construction.initializers, construction.calls);
                for (auto& custom : constructors) resolve_methods(custom.nodes, custom.calls);
                if (has_body) co_await expect(close_brace, msg::expected_block_end);
                const bool custom_only = std::ranges::any_of(constructors, [](const auto& item) { return item.kind == constructor_kind::custom; });
                // A field constructor accepts every stored field directly. An init
                // block or a computed field can impose additional invariants.
                decl.fieldwise_constructor = !construction.base_initializer && (construction.primary
                    ? construction.steps.empty() && construction.primary_fields == fields.size() && construction.parameters.size() == fields.size()
                    : !custom_only && std::ranges::all_of(construction.steps, [](const auto& step) { return step.field.has_value(); }));
                if (construction.primary || (!custom_only && (construction.base_initializer || !construction.steps.empty())))
                    publish_constructor(unit, decl, receiver_type, construction);
                for (const auto& custom : constructors) publish_constructor(unit, decl, receiver_type, construction, &custom);
            }
            if (!decl.properties.empty()) {
                std::set<std::string_view> names;
                for (const auto& field : *decl.fields) names.insert(field.name.text(source));
                for (auto& property : decl.properties) {
                    const auto key = property.member.name.text(source);
                    if (!property.stored) {
                        if (!names.insert(key).second)
                            output.syntax_diagnostics.push_back(output.diagnostic(property.member.name, msg::duplicate_declaration, key));
                        continue;
                    }
                    const auto field = std::ranges::find_if(*decl.fields, [&](const auto& item) { return item.name.offset == property.member.name.offset; });
                    if (field != decl.fields->end()) property.member.initializer = field->initializer;
                }
            }
            if (!mapping_positions.empty()) {
                const auto base = output.tree.nodes.size();
                append_fragment(mapping_positions, 0, mapping_positions.size());
                for (auto& field : decl.mapped_fields) {
                    for (auto& selector : field.selectors) {
                        if (auto* index = std::get_if<mapping_index>(&selector)) {
                            index->first.index += base;
                            if (index->last) index->last->index += base;
                        }
                    }
                }
            }
            active_patterns = {};
            co_return add(start, std::move(decl));
        }

        parse_task parser::parse_enum(compilation_unit& unit) {
            const auto keyword = co_await take();
            const auto name = co_await expect(identifier, msg::expected_enum_name);
            native_type_declaration data{};
            data.name = span_of(name);
            data.final_ = true;
            data.fields.emplace();
            if (current.kind == less) data.patterns = co_await parse_patterns(pattern_context::record);
            bool sum = !data.patterns.empty();
            co_await expect(open_brace, msg::expected_block);
            std::vector<native_type_declaration> cases;
            do {
                const auto item = co_await expect(identifier, msg::expected_enumerator);
                if (!item.length) break;
                auto& variant = cases.emplace_back();
                variant.name = span_of(item);
                variant.enum_owner = data.name;
                variant.variant_index = cases.size() - 1;
                variant.final_ = true;
                auto& fields = variant.fields.emplace();
                std::set<std::string_view> identifiers;
                active_patterns = data.patterns;
                if (!data.patterns.empty()) case_identifiers = &identifiers;
                if (current.kind == open_parenthesis) {
                    sum = true;
                    co_await take();
                    while (current.kind != close_parenthesis && current.kind != end_of_file) {
                        source_span field{ current.offset, 0 };
                        if (current.kind == identifier && (co_await next_kind()) == colon) {
                            field = span_of(co_await take());
                            co_await take();
                        }
                        const auto type = co_await parse_path(msg::expected_parameter_type);
                        fields.emplace_back(field, type);
                        if (current.kind != comma) break;
                        co_await take();
                    }
                    if (fields.size() > 1) for (const auto& field : fields) {
                        if (!field.name.length) output.syntax_diagnostics.push_back(output.diagnostic(field.type, msg::variant_field_name));
                    }
                    co_await expect(close_parenthesis, msg::expected_parameters_end);
                }
                std::vector<node_id> methods;
                std::vector<std::pair<node_id, node_id>> calls;
                if (current.kind == open_brace) {
                    sum = true;
                    co_await take();
                    while (current.kind != close_brace && current.kind != end_of_file) {
                        if (current.kind == semicolon) {
                            co_await take();
                            continue;
                        }
                        const auto access = co_await parse_access();
                        if (!starts_function(current.kind) && current.kind != mut_keyword && current.text(source) != "view") {
                            report(msg::invalid_function_modifier);
                            break;
                        }
                        sibling_calls = &calls;
                        auto method = co_await parse_function({}, false, {}, !data.patterns.empty());
                        sibling_calls = nullptr;
                        active_patterns = data.patterns;
                        auto& fn = std::get<function_declaration>(output.tree.nodes[method.index].value);
                        fn.owner = variant.name;
                        fn.enum_owner = data.name;
                        fn.visibility = access.visibility.value_or(member_visibility::public_);
                        fn.friends = access.friends;
                        if (fn.is_static || fn.overloaded_operator != bad_token || fn.destructor) report(msg::invalid_function_modifier);
                        insert_receiver(fn, variant.name, false);
                        methods.push_back(method);
                        if (previous_kind != close_brace) require_separator();
                    }
                    co_await expect(close_brace, msg::expected_block_end);
                }
                case_identifiers = nullptr;
                active_patterns = {};
                // A standalone case captures only its own dependencies. A
                // method can use an additional parameter absent from fields.
                auto receiver = variant.local_name(source);
                for (std::size_t i = 0; i < data.patterns.size(); ++i) {
                    const auto& parameter = data.patterns[i];
                    const auto spelling = parameter.spelling.text(source);
                    if (!identifiers.contains(spelling)) continue;
                    receiver += variant.patterns.empty() ? "<" : ",";
                    receiver += spelling;
                    variant.patterns.push_back(parameter);
                    variant.enum_parameters.push_back(i);
                }
                if (!variant.patterns.empty()) receiver += ">";
                for (const auto [call, argument] : calls) {
                    auto& invocation = std::get<call_expression>(output.tree.nodes[call.index].value);
                    output.tree.nodes[argument.index].value = name_expression{};
                    invocation.implicit_receiver = argument;
                }
                for (const auto method : methods) {
                    auto& fn = std::get<function_declaration>(output.tree.nodes[method.index].value);
                    fn.parameters.front().receiver_type = receiver;
                    fn.patterns.insert(fn.patterns.begin(), variant.patterns.begin(), variant.patterns.end());
                    unit.members.push_back(method);
                    if (on_member) on_member(file_index, method, output.tree.nodes);
                }
                data.variants.push_back({ variant.name, fields.size(), variant.enum_parameters });
                if (current.kind != comma) break;
                co_await take();
            } while (current.kind != close_brace && current.kind != end_of_file);
            co_await expect(close_brace, msg::expected_block_end);
            if (!sum) {
                std::vector<source_span> members;
                for (const auto& variant : data.variants) members.push_back(variant.name);
                co_return add(keyword.offset, enum_declaration{ span_of(name), std::move(members) });
            }
            for (auto& variant : cases) {
                const auto start = variant.name.offset;
                const auto end = variant.variant_index + 1 < cases.size() ? cases[variant.variant_index + 1].name.offset : previous_end - 1;
                const auto node = add(start, std::move(variant));
                output.tree.nodes[node.index].span.length = end > start ? end - start : 0;
                publish_member(unit, node);
            }
            co_return add(keyword.offset, std::move(data));
        }

        parser_task<bool> parser::starts_record_template_parameter() {
            if (current.kind != identifier || (co_await next_kind()) != less || !machine_tokens.empty()) co_return false;
            const auto end = previous_end;
            const auto kind = previous_kind;
            const auto saved = co_await take();
            const bool signature = (co_await next_kind()) == identifier && lookahead.front().text(source) == "class";
            lookahead.push_front(current);
            current = saved;
            previous_end = end;
            previous_kind = kind;
            co_return signature;
        }

        parser_task<template_pattern> parser::parse_record_template_parameter() {
            const auto start = current.offset;
            template_pattern pattern{};
            co_await expect(identifier, msg::expected_template_parameter);
            co_await take(); // <
            std::set<std::string_view> names;
            for (;;) {
                if (current.kind != identifier || current.text(source) != "class") {
                    report(msg::expected_template_parameter);
                    break;
                }
                co_await take();
                ++pattern.record_template_arity;
                if (current.kind == identifier) {
                    if (!names.insert(current.text(source)).second) report(msg::duplicate_template_parameter);
                    co_await expect(identifier, msg::expected_template_parameter);
                }
                if (current.kind != comma) break;
                co_await take();
            }
            // Leave the second '>' of '>>' for the enclosing function template.
            if (current.kind == shift_right) {
                ++current.offset;
                --current.length;
                current.kind = greater;
                previous_end = current.offset;
            } else co_await expect(greater, msg::expected_template_end);
            pattern.spelling = { start, previous_end - start };
            co_return pattern;
        }

        parser_task<template_pattern> parser::parse_pattern() {
            const auto start = current.offset;
            template_pattern pattern{};
            if (current.kind == val_keyword) {
                co_await take();
                pattern.value_parameter = true;
                pattern.spelling = span_of(co_await expect(identifier, msg::expected_template_parameter));
                co_await expect(colon, msg::expected_parameter_colon);
                pattern.annotation = co_await parse_path(msg::expected_parameter_type);
            } else if (current.kind == floating_number || (current.kind == minus && (co_await next_kind()) == floating_number)) {
                const bool negative = current.kind == minus;
                if (negative) co_await take();
                const auto value = co_await take();
                const auto number = negative ? -value.floating_value : value.floating_value;
                if (value.text(source).ends_with('f') || value.text(source).ends_with('F')) pattern.literal = static_cast<float>(number);
                else pattern.literal = number;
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
                    pattern.annotation = co_await parse_path(msg::expected_parameter_type);
                }
            }
            if (current.kind == ellipsis) {
                pattern.pack = true;
                co_await take();
            }
            co_return pattern;
        }

        parser_task<std::vector<template_pattern>> parser::parse_patterns(pattern_context context) {
            bool has_default = false;
            std::vector<template_pattern> patterns;
            co_await take();
            for (;;) {
                auto direction = variance::invariant;
                if (context == pattern_context::variant && (current.text(source) == "out" || current.text(source) == "in") && (co_await next_kind()) == identifier) {
                    direction = current.text(source) == "out" ? variance::out : variance::in;
                    co_await take();
                }
                if (context == pattern_context::function && (co_await starts_record_template_parameter()))
                    patterns.push_back(co_await parse_record_template_parameter());
                else
                    patterns.push_back(co_await parse_pattern());
                patterns.back().direction = direction;
                if ((context == pattern_context::record || context == pattern_context::named_type) && current.kind == equals) {
                    if (patterns.back().pack || patterns.back().annotation) report(msg::expected_template_parameter);
                    co_await take();
                    patterns.back().default_type = co_await parse_path(msg::expected_template_parameter);
                    has_default = true;
                } else if (has_default) report(msg::expected_template_parameter);
                if (current.kind != comma) break;
                if (patterns.back().pack) report(msg::pack_invalid);
                co_await take();
            }
            if (context == pattern_context::named_type && current.kind == greater_equals) {
                // In using ptr<T>=T* the '=' starts the alias definition.
                ++current.offset;
                --current.length;
                current.kind = equals;
                previous_end = current.offset;
            } else co_await expect(greater, msg::expected_template_end);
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

        parse_task parser::parse_extension(compilation_unit& unit) {
            co_await take();
            extension_block block{ co_await parse_path(msg::expected_native_name, false) };
            if (current.kind == less) {
                block.patterns = co_await parse_patterns(pattern_context::other);
                block.receiver.length = previous_end - block.receiver.offset;
                for (const auto& p : block.patterns)
                    if (p.annotation || p.pack || p.integer_literal) report(msg::expected_template_parameter);
                std::erase_if(block.patterns, [&](const auto& p) {
                    const auto name = p.spelling.text(source);
                    return lookup_type(name) != type_symbol::error || name.find_first_of(".<[*?") != name.npos;
                });
            }
            active_patterns = block.patterns;
            if (current.kind == colon) {
                do {
                    co_await take();
                    block.interfaces.push_back(co_await parse_path(msg::expected_native_name));
                } while (current.kind == comma);
            }
            if (current.kind == identifier && current.text(source) == "where") {
                if (block.patterns.empty()) report(msg::constraint_template);
                co_await take();
                block.constraint = co_await parse_constraint(false);
            }
            co_await expect(open_brace, msg::expected_block);
            while (current.kind != close_brace && current.kind != end_of_file) {
                if (current.kind == semicolon) {
                    co_await take();
                    continue;
                }
                annotation_group annotations;
                if (current.kind == open_bracket) annotations = co_await parse_annotations();
                const auto modifiers = co_await parse_dispatch();
                if (modifiers.virtual_ || modifiers.abstract || modifiers.final_ || (modifiers.override_ && block.interfaces.empty()))
                    report(msg::invalid_function_modifier);
                if (current.kind == close_brace || current.kind == end_of_file) {
                    report(msg::expected_modified_function);
                    break;
                }
                if (!starts_function(current.kind) && !ambiguous_specifier() && current.text(source) != "private" && current.text(source) != "public") {
                    report(msg::expected_modified_function);
                    co_await take();
                    continue;
                }
                const auto begin = current.offset;
                const auto method = co_await parse_function({}, false, {}, false, &block);
                if (current.offset == begin) {
                    co_await take();
                    continue;
                }
                annotate_function(method, annotations);
                block.methods.push_back({ method, modifiers.override_ });
                publish_member(unit, method);
            }
            active_patterns = {};
            block.closing_brace = span_of(co_await expect(close_brace, msg::expected_block_end));
            output.tree.extensions.push_back(std::move(block));
            co_return node_id{};
        }

        parse_task parser::parse_concept() {
            co_await take();
            concept_declaration decl{ span_of(co_await expect(identifier, msg::expected_function_name)) };
            if (current.kind == less) decl.patterns = co_await parse_patterns(pattern_context::other);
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
            if (current.kind == less) decl.patterns = co_await parse_patterns(structural ? pattern_context::other : pattern_context::variant);
            const source_span receiver{ decl.name.offset, previous_end - decl.name.offset };
            if (!structural && current.kind == colon) {
                do {
                    co_await take();
                    decl.bases.push_back(co_await parse_path(msg::expected_native_name));
                } while (current.kind == comma);
            }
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
                annotation_group annotations;
                if (current.kind == open_bracket) annotations = co_await parse_annotations();
                const auto begin = current.offset;
                active_patterns = decl.patterns.empty() ? std::span(&self, 1) : std::span<const template_pattern>(decl.patterns);
                sibling_calls = &calls;
                const auto modifiers = co_await parse_dispatch();
                const auto method = co_await parse_function(std::nullopt, true);
                take_shutup(annotations, output.tree[method].span);
                attach_annotations(annotations, std::get<function_declaration>(output.tree[method].value).name);
                sibling_calls = nullptr;
                auto* fn = std::get_if<function_declaration>(&output.tree.nodes[method.index].value);
                if (!fn || current.offset == begin) {
                    report(msg::expected_modified_function);
                    if (current.offset == begin) co_await take();
                    continue;
                }
                names.push_back(fn->name.text(source));
                fn->modifiers = modifiers;
                if (!fn->body()) {
                    if (!structural && !fn->patterns.empty()) output.syntax_diagnostics.push_back(output.diagnostic(fn->name, msg::virtual_template));
                    decl.requirements.push_back(std::move(*fn));
                    decl.requirement_headers.push_back(output.tree[method].span);
                    auto dependent = [&](source_span type) {
                        const auto name = type.text(source);
                        return name.contains("Self") || std::ranges::any_of(decl.associated, [&](const auto& p) {
                            return name == p.name.text(source);
                        });
                    };
                    const auto& requirement = decl.requirements.back();
                    const bool hidden = (requirement.return_type && dependent(*requirement.return_type)) ||
                        std::ranges::any_of(requirement.parameters, [&](const auto& p) { return dependent(p.type); });
                    if (!structural && !hidden) {
                        // Keep an ordinary method symbol for overload resolution and
                        // effects. Its implementation is selected at run time.
                        auto dispatch = decl.requirements.back();
                        if (dispatch.has_constant_parameters() || std::ranges::any_of(dispatch.parameters, &parameter::pack))
                            report(msg::invalid_function_modifier);
                        dispatch.owner = decl.name;
                        dispatch.dynamic_dispatch = true;
                        dispatch.modifiers.abstract = true;
                        dispatch.patterns = decl.patterns;
                        insert_receiver(dispatch, receiver, false);
                        if (!decl.patterns.empty()) dispatch.parameters.front().receiver_type = applied_type_name(decl.name, decl.patterns, source);
                        output.tree.nodes[method.index].value = block_statement{};
                        dispatch.implementation = method;
                        publish_member(unit, add(begin, std::move(dispatch)));
                        continue;
                    }
                    output.tree.nodes.pop_back();
                    continue;
                }
                fn->owner = decl.name;
                if (!structural && fn->patterns.empty()) {
                    // Virtual methods need a fixed signature before dispatch.
                    fn->deduce_result = false;
                    fn->patterns = decl.patterns;
                    fn->modifiers.virtual_ = true;
                    insert_receiver(*fn, receiver, false);
                    if (!decl.patterns.empty()) fn->parameters.front().receiver_type = applied_type_name(decl.name, decl.patterns, source);
                } else {
                    // Structural defaults specialize the receiver at the call site.
                    fn->interface_default = true;
                    fn->patterns.insert(fn->patterns.begin(), self);
                    insert_receiver(*fn, decl.name, true);
                }
                decl.defaults.push_back(method);
                publish_member(unit, method);
            }
            for (const auto& [call, receiver] : calls) {
                auto& invocation = std::get<call_expression>(output.tree.nodes[call.index].value);
                if (!std::ranges::contains(names, invocation.name.text(source))) {
                    if (!decl.bases.empty()) {
                        output.tree.nodes[receiver.index].value = name_expression{};
                        invocation.implicit_receiver = receiver;
                    }
                    continue;
                }
                output.tree.nodes[receiver.index].value = name_expression{};
                invocation.arguments.insert(invocation.arguments.begin(), receiver);
                invocation.method = true;
            }
            co_await expect(close_brace, msg::expected_block_end);
            active_patterns = {};
            if (!structural && decl.name.length) {
                native_type_declaration handle{ decl.name, std::vector<native_field>{} };
                handle.patterns = decl.patterns;
                handle.interfaces = decl.bases;
                handle.is_interface = true;
                publish_member(unit, add(decl.name.offset, std::move(handle)));
            }
            output.tree.interfaces.push_back(std::move(decl));
            co_return node_id{};
        }

        parse_task parser::parse_function(std::optional<external_declaration> external, bool interface_member, source_span constructor_type, bool generic_owner, const extension_block* extension) {
            const auto start = current.offset;
            function_contracts contracts;
            if (!external && !sibling_calls && current.kind == identifier && (current.text(source) == "private" || current.text(source) == "public")) {
                contracts.file_private = current.text(source) == "private";
                co_await take();
            }
            bool pure = false;
            bool is_static = false;
            auto access = borrow_kind::none;
            bool nonthrowing = false;
            bool unsafe_call = false;
            bool naked = false;
            bool asynchronous = false;
            auto inlining = inline_policy::none;
            auto evaluation = evaluation_policy::ordinary;
            while (current.kind != function_keyword) {
                if (current.kind == mut_keyword || (current.kind == identifier && current.text(source) == "view")) {
                    if (access != borrow_kind::none || is_static) report(msg::invalid_function_modifier);
                    else access = current.kind == mut_keyword ? borrow_kind::mut : borrow_kind::view;
                    co_await take();
                    continue;
                }
                if (current.kind == identifier && current.text(source) == "async") {
                    if (asynchronous || external || sibling_calls || interface_member) report(msg::async_signature);
                    asynchronous = true;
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
                        (current.kind == val_keyword || current.kind == var_keyword || current.kind == open_brace) && !(co_await starts_extension_property())) {
                        co_return co_await parse_constant_statement(start, line_mode::statement);
                    }
                    continue;
                }
                if (current.kind == unsafe_keyword) {
                    if (unsafe_call) report(msg::invalid_function_modifier, syntax_diagnostic::correction::duplicate_modifier);
                    unsafe_call = true;
                    co_await take();
                    continue;
                }
                auto modifier = [&](bool& flag, bool allow_external = false) {
                    if (flag) report(msg::invalid_function_modifier, syntax_diagnostic::correction::duplicate_modifier);
                    else if (external && !allow_external) report(msg::invalid_function_modifier);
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
                    if (nonthrowing) report(msg::invalid_function_modifier, syntax_diagnostic::correction::duplicate_modifier);
                    nonthrowing = true;
                } else if (current.kind == pure_keyword) {
                    if (pure) report(msg::invalid_function_modifier, syntax_diagnostic::correction::duplicate_modifier);
                    else if (external) report(msg::invalid_function_modifier);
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
            const bool extension_getter = !external && !sibling_calls && !constructor_type.length && current.kind == val_keyword;
            const bool explicit_conversion = current.kind == identifier && current.text(source) == "explicit";
            if (explicit_conversion) co_await take();
            const bool operator_function = !external && !constructor_type.length && current.kind == identifier && current.text(source) == "operator";
            const bool destructor = !operator_function && current.kind == tilde;
            token name{};
            if (operator_function) {
                const auto marker = co_await take();
                if (current.kind == open_parenthesis && (co_await next_kind()) != close_parenthesis) {
                    name = marker;
                    name.kind = conversion_operator;
                } else {
                    name = co_await take();
                    if (name.kind == function_keyword && current.kind == identifier && current.text(source) == "await")
                        name = co_await take();
                    if (name.kind == identifier && name.text(source) == "await") name.kind = await_expression;
                    else if (name.kind == open_parenthesis) {
                        co_await expect(close_parenthesis, msg::expected_parameters_end);
                        name.kind = call_operator;
                    } else if (name.kind == open_bracket) {
                        co_await expect(close_bracket, msg::expected_subscript_end);
                        name.kind = index_get;
                        if (current.kind == equals) {
                            name.kind = index_set;
                            co_await take();
                        }
                    } else if ((name.kind == plus || name.kind == minus) && current.kind == name.kind && current.offset == previous_end) {
                        co_await take();
                        name.kind = name.kind == plus ? increment_operator : decrement_operator;
                    }
                    name.length = previous_end - name.offset;
                }
            } else {
                if (destructor) co_await take();
                else if (extension_getter) co_await take();
                else if (!constructor_type.length) co_await expect(function_keyword, msg::expected_modified_function);
                else is_static = true;
                name = co_await expect(identifier, msg::expected_function_name);
            }
            if (explicit_conversion && name.kind != conversion_operator) report(msg::invalid_function_modifier);
            source_span receiver{};
            const auto first = name.offset;
            std::vector<template_pattern> patterns;
            for (;;) {
                if (current.kind == less) {
                    if (external) report(msg::invalid_function_modifier);
                    patterns = co_await parse_patterns(pattern_context::function);
                }
                while (current.kind == open_bracket && (co_await next_kind()) == close_bracket) {
                    co_await take();
                    co_await take();
                }
                if (current.kind != dot) break;
                if (external || sibling_calls) report(msg::invalid_function_modifier);
                receiver = { first, previous_end - first };
                patterns.clear();
                co_await take();
                name = co_await expect(identifier, msg::expected_function_name);
            }
            if (extension) {
                if (receiver.length || is_static || operator_function || extension_getter) report(msg::invalid_function_modifier);
                receiver = extension->receiver;
                patterns.insert(patterns.begin(), extension->patterns.begin(), extension->patterns.end());
            }
            if (!patterns.empty()) active_patterns = patterns;
            if (!sibling_calls && !receiver.length && access != borrow_kind::none) report(msg::invalid_function_modifier);
            if (!extension_getter) co_await expect(open_parenthesis, msg::expected_parameters);

            std::vector<parameter> parameters;
            if (receiver.length) parameters.push_back({ { name.offset, 0 }, receiver });
            while (!extension_getter && current.kind != close_parenthesis && current.kind != end_of_file) {
                if (external && current.kind == ellipsis) {
                    if (parameters.empty() || external->dynamic() || std::ranges::any_of(parameters, [](const auto& p) { return p.default_value.has_value(); }))
                        report(msg::ffi_variadic);
                    external->c_variadic = true;
                    co_await take();
                    break;
                }
                annotation_group annotations;
                if (current.kind == open_bracket) annotations = co_await parse_annotations();
                const bool block = current.kind == inline_keyword && interface_member;
                if (block) co_await take();
                const bool required = current.kind == constexpr_keyword;
                if (required) {
                    if (external) report(msg::invalid_function_modifier);
                    co_await take();
                }
                const bool move_parameter = !parsing_constructor && current.kind == identifier &&
                    current.text(source) == "move" && (co_await next_kind()) == identifier;
                if (move_parameter) {
                    if (external || required || block) report(msg::invalid_function_modifier);
                    co_await take();
                }
                const bool deferred = current.kind == identifier && current.text(source) == "defer" && (co_await next_kind()) == identifier;
                if (deferred) {
                    if (external || interface_member || required || block || parsing_constructor) report(msg::invalid_function_modifier);
                    co_await take();
                }
                auto prefix_borrow = borrow_kind::none;
                const bool mutable_reference = co_await starts_mut_ref();
                if (mutable_reference) co_await take();
                const bool reference = current.kind == identifier && current.text(source) == "ref" && (co_await next_kind()) == identifier;
                if (reference) {
                    prefix_borrow = mutable_reference ? borrow_kind::mut : borrow_kind::view;
                    co_await take();
                } else if (current.kind == identifier && (current.text(source) == "view" || (parsing_constructor && current.text(source) == "move")) &&
                    (co_await next_kind()) == identifier) {
                    if (parsing_constructor && parameters.empty())
                        parsing_constructor->kind = current.text(source) == "move" ? constructor_kind::move : constructor_kind::copy;
                    prefix_borrow = current.text(source) == "move" ? borrow_kind::mut : borrow_kind::view;
                    co_await take();
                }
                const auto parameter_name = co_await expect(identifier, msg::expected_parameter_name);
                attach_annotations(annotations, span_of(parameter_name));
                if (!deferred && !external && !interface_member && parameter_name.length && (current.kind == comma || current.kind == close_parenthesis)) {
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
                    if (move_parameter && prefix_borrow != borrow_kind::none) report(msg::invalid_function_modifier);
                    parameters.back().move_parameter = move_parameter;
                    parameters.back().borrow = prefix_borrow;
                    parameters.back().reference = reference;
                    if (current.kind != comma) break;
                    co_await take();
                    continue;
                }
                co_await expect(colon, msg::expected_parameter_colon);
                auto borrow = prefix_borrow;
                if (deferred) {
                    template_pattern pattern{ {parameter_name.offset, 0}, {}, {} };
                    pattern.implicit = true;
                    if (!patterns.empty() && patterns.back().pack) patterns.insert(patterns.end() - 1, pattern);
                    else patterns.push_back(pattern);
                    active_patterns = patterns;
                }
                const bool value_parameter = current.kind == identifier && current.text(source) == "value" && (co_await next_kind()) == identifier;
                if (value_parameter) {
                    if (prefix_borrow != borrow_kind::none || move_parameter || deferred || required || block || external) report(msg::invalid_function_modifier);
                    co_await take();
                }
                const auto type_start = current.offset;
                if (current.kind == mut_keyword || (current.kind == identifier && current.text(source) == "view")) {
                    if (value_parameter) report(msg::invalid_function_modifier);
                    borrow = current.kind == mut_keyword ? borrow_kind::mut : borrow_kind::view;
                    co_await take();
                }
                // A leading view on a pointer belongs to its pointee. Parentheses
                // pass the pointer itself by reference for this call.
                const bool grouped = borrow == borrow_kind::view && current.kind == open_parenthesis;
                source_span type;
                if (grouped) type = co_await parse_function_type(true);
                else type = co_await parse_path(msg::expected_parameter_type);
                if (!grouped && !reference && borrow == borrow_kind::view && pointer_spelling(path_name(type.text(source)))) {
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
                if ((move_parameter || deferred) && (pack || borrow != borrow_kind::none)) report(msg::invalid_function_modifier);
                parameters.back().move_parameter = move_parameter;
                parameters.back().value_parameter = value_parameter;
                parameters.back().deferred = deferred;
                parameters.back().inline_block = block;
                parameters.back().reference = reference;
                if (current.kind == equals) {
                    if (pack || deferred || borrow != borrow_kind::none) report(msg::invalid_default_parameter);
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
            if (!extension_getter) co_await expect_list_end(msg::expected_parameters_end);

            std::optional<source_span> return_type;
            std::optional<source_span> deferred_result;
            auto result_reference = borrow_kind::none;
            if (constructor_type.length && current.kind == colon) {
                co_await take();
                const auto target = co_await expect(identifier, msg::expected_constructor_target);
                if (target.text(source) != "this" && target.text(source) != "super") report(msg::expected_constructor_target);
                call_expression delegate{ span_of(name), {} };
                delegate.delegation = true;
                parsing_constructor->super = target.text(source) == "super";
                delegate.base_init = parsing_constructor->super;
                parsing_constructor->delegation = co_await parse_arguments(target.offset, std::move(delegate), false);
            } else if (current.kind == colon) {
                co_await take();
                const bool writable = co_await starts_mut_ref();
                if (writable) co_await take();
                if (current.kind == identifier && current.text(source) == "ref" && (co_await next_kind()) == identifier) {
                    result_reference = writable ? borrow_kind::mut : borrow_kind::view;
                    co_await take();
                }
                if (current.kind == identifier && current.text(source) == "defer" && (co_await next_kind()) == identifier) {
                    if (external || interface_member || asynchronous || result_reference != borrow_kind::none) report(msg::invalid_function_modifier);
                    co_await take();
                    deferred_result = co_await parse_path(msg::expected_result_type);
                } else {
                    return_type = co_await parse_path(msg::expected_result_type);
                    if (return_type->text(source) == "never") contracts.noreturn = true;
                }
            }
            if (extension_getter) {
                if (!receiver.length || result_reference != borrow_kind::none || asynchronous || unsafe_call || naked) report(msg::invalid_property);
                if (current.kind == identifier && current.text(source) == "get") {
                    co_await take();
                    if (current.kind == open_parenthesis) {
                        co_await take();
                        co_await expect(close_parenthesis, msg::expected_parameters_end);
                    }
                } else if (current.kind != equals) report(msg::invalid_property);
            }
            if (constructor_type.length) {
                if (return_type || !patterns.empty()) report(msg::invalid_function_modifier);
                return_type = constructor_type;
            }
            const bool implicit_receiver = sibling_calls && (name.kind == await_expression || name.kind == call_operator || name.kind == index_get || name.kind == index_set);
            if (operator_function && (operator_name(name.kind, parameters.size() + implicit_receiver).empty() ||
                receiver.length || (!return_type && name.kind != index_set && name.kind != increment_operator && name.kind != decrement_operator && infix_precedence(name.kind) != assignment) ||
                std::ranges::any_of(parameters, [](const parameter& p) { return p.default_value || p.pack; }))) {
                output.syntax_diagnostics.push_back(output.diagnostic(span_of(name), msg::invalid_operator_header));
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
                contracts.batch = std::make_shared<const batch_specialization>(operation, factory);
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
                co_await take();
                if (post && current.kind == identifier && current.text(source) == "result" &&
                    (co_await next_kind()) == identifier && !lookahead.empty() && lookahead.front().text(source) == "from") {
                    if (!contracts.result_sources.parameters.empty()) report(msg::invalid_source_contract);
                    co_await take();
                    co_await take();
                    const bool group = current.kind == open_parenthesis;
                    if (group) co_await take();
                    auto origin = [&](token part) -> std::size_t {
                        if (part.text(source) == "this") return std::size_t(-1);
                        for (std::size_t i = 0; i < parameters.size(); ++i)
                            if (parameters[i].name.text(source) == part.text(source)) return i;
                        output.syntax_diagnostics.push_back(output.diagnostic(span_of(part), msg::invalid_source_contract));
                        return 0;
                    };
                    auto& sources = contracts.result_sources;
                    const auto first = origin(co_await expect(identifier, msg::invalid_source_contract));
                    if (group && current.kind == question) {
                        sources.condition = first;
                        co_await take();
                        sources.parameters.push_back(origin(co_await expect(identifier, msg::invalid_source_contract)));
                        co_await expect(colon, msg::invalid_source_contract);
                        sources.parameters.push_back(origin(co_await expect(identifier, msg::invalid_source_contract)));
                    } else {
                        sources.parameters.push_back(first);
                        while (group && current.kind == comma) {
                            co_await take();
                            sources.parameters.push_back(origin(co_await expect(identifier, msg::invalid_source_contract)));
                        }
                    }
                    if (group) co_await expect(close_parenthesis, msg::expected_arguments_end);
                    continue;
                }
                if (external && post) report(msg::invalid_resource_contract);
                if (!post && !safety && contracts.accepts_all) report(msg::requires_all);
                if (!post && !safety && current.kind == true_keyword) {
                    if (contracts.constrains_inputs()) report(msg::requires_all);
                    contracts.accepts_all = true;
                    co_await take();
                    continue;
                }
                const auto first_condition = contracts.conditions.size();
                const auto first_owner = contracts.ownership.size();
                for (;;) {
                    const auto begin = current.offset;
                    const bool release = post && current.kind == bang;
                    if (release) co_await take();
                    const auto predicate = current.text(source);
                    const bool exclusive = predicate == "__exclusive" || predicate == "dibs";
                    if (current.kind == identifier && (exclusive || predicate == "__readable" ||
                        predicate == "__writable" || predicate == "__aligned" || predicate == "disjoint") &&
                        (co_await next_kind()) == open_parenthesis) {
                        co_await take();
                        co_await take();
                        const auto operand = co_await parse_operand(parameters, false);
                        const auto* parameter = std::get_if<std::size_t>(&operand);
                        if (!parameter) report(msg::invalid_resource_contract);
                        if (exclusive) {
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
                if (current.kind == else_keyword && (co_await next_kind()) == throw_keyword) {
                    if (post || safety || first_condition == contracts.conditions.size() || first_owner != contracts.ownership.size())
                        report(msg::contract_failure);
                    co_await take();
                    co_await take();
                    const auto failure = co_await parse_path(msg::contract_failure, false);
                    for (auto j = first_condition; j < contracts.conditions.size(); ++j)
                        contracts.conditions[j].failure = failure;
                }
            }
            const bool try_body = current.kind == try_keyword && !constructor_type.length && !destructor && !extension_getter;
            if (interface_member && current.kind != open_brace && current.kind != equals && !try_body) {
                active_patterns = {};
                function_declaration fn{
                    .name = span_of(name),
                    .parameters = std::move(parameters),
                    .return_type = return_type,
                    .implementation = std::make_shared<const external_declaration>(source_span{}, external_abi::invalid),

                    .declared_pure = pure,
                    .inlining = inlining,
                    .evaluation = evaluation,
                    .unsafe_call = unsafe_call,
                    .declared_noexcept = nonthrowing,
                    .patterns = std::move(patterns),
                    .contracts = std::move(contracts),

                    .receiver_access = access,
                    .is_static = is_static,
                    .result_reference = result_reference
                };
                co_return add(start, std::move(fn));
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
                        output.tree.nodes[arg.index].ref_prefix = param.reference;
                        call.arguments.push_back(arg);
                    }
                    const auto invoke = add(target.offset, std::move(call));
                    output.tree.nodes[invoke.index].ref_prefix = result_reference != borrow_kind::none;
                    external->forwarded_call = invoke;
                    const bool returns_value = return_type && return_type->text(source) != "void";
                    const auto statement = returns_value ? add(target.offset, return_statement{ invoke })
                        : add(target.offset, expression_statement{ invoke });
                    block_statement block;
                    block.statements.push_back(statement);
                    external->fallback = add(fallback.offset, std::move(block));
                }
            }
            if (external && current.kind != open_brace && current.kind != equals && (!try_body || line_break_before_current())) {
                active_patterns = {};
                function_declaration fn{
                    .name = span_of(name),
                    .parameters = std::move(parameters),
                    .return_type = return_type,
                    .implementation = std::make_shared<const external_declaration>(std::move(*external)),

                    .inlining = inlining,
                    .evaluation = evaluation,
                    .unsafe_call = unsafe_call,
                    .declared_noexcept = nonthrowing,
                    .contracts = std::move(contracts),
                    .result_reference = result_reference
                };
                co_return add(start, std::move(fn));
            }
            if (external) report(msg::external_body);
            std::vector<std::pair<node_id, node_id>> implicit_calls;
            auto* enclosing_calls = sibling_calls;
            if (receiver.length) sibling_calls = &implicit_calls;
            if (!parameters.empty() && parameters.back().pack)
                active_parameter_pack = parameters.back().name.text(source);
            node_id body;
            const bool expression_body = current.kind == equals && !constructor_type.length;
            const auto prior_returns = value_returns;
            const auto outer_callback = std::exchange(returns_callback, return_type && function_type_spelling(path_name(return_type->text(source))));
            const auto prior_yields = yield_count;
            if (constructor_type.length) {
                parsing_constructor->body_start = output.tree.nodes.size();
                if (current.kind == equals) {
                    co_await take();
                    if (current.kind == identifier && (current.text(source) == "default" || current.text(source) == "delete")) {
                        parsing_constructor->implementation = current.text(source) == "default" ? special_member::defaulted : special_member::deleted;
                        co_await take();
                    } else report(msg::invalid_constructor_body);
                    body = add(start, block_statement{});
                } else if (current.kind == open_brace) {
                    constructor_body = true;
                    body = co_await parse_block();
                    constructor_body = false;
                } else {
                    if (!parsing_constructor->delegation) report(msg::invalid_constructor_body);
                    body = add(start, block_statement{});
                }
            } else if (expression_body) {
                const auto marker = co_await take();
                node_id result{};
                if (operator_function && name.kind == double_equals && parameters.size() == 2 &&
                    current.kind == identifier && current.text(source) == "default" && (co_await next_kind()) != open_parenthesis) {
                    const auto keyword = co_await take();
                    binary_expression equality{ implicit_reference(parameters[0].name), double_equals,
                        implicit_reference(parameters[1].name), span_of(keyword) };
                    equality.default_equality = true;
                    result = add(marker.offset, return_statement{ add(keyword.offset, std::move(equality)) });
                } else if (sibling_calls && !is_static && name.text(source) == library_roles::default_hash && parameters.empty() &&
                           current.kind == identifier && current.text(source) == "default" && (co_await next_kind()) != open_parenthesis) {
                    const auto keyword = co_await take();
                    const source_span self{ keyword.offset, 0 };
                    const auto instance = implicit_reference(self);
                    call_expression base{ span_of(name), { implicit_reference(self) } };
                    base.protocol_member = "$base_hash";
                    base.method = true;
                    base.super_call = true;
                    call_expression fields{ span_of(keyword), { instance, add(keyword.offset, std::move(base)) } };
                    fields.protocol_member = "$hash_fields";
                    result = add(marker.offset, return_statement{ add(keyword.offset, std::move(fields)) });
                } else result = co_await parse_return_value(marker.offset);
                body = add(marker.offset, block_statement{ { result } });
            } else {
                // A generic owner's patterns are attached after parsing its
                // methods. Their bodies must survive for later specialization.
                const bool simple_provider = (bodies.declarations_only || bodies.completion_offset) && !external && !interface_member && !generic_owner && !destructor &&
                    (bodies.declarations_only || (!sibling_calls && return_type)) &&
                    patterns.empty() && !asynchronous && evaluation == evaluation_policy::ordinary && inlining == inline_policy::none;
                if (const auto count = simple_provider ? indexed_block_tokens(return_type.has_value()) : 0) {
                    // Keep the original definition span and token flags. The
                    // binder consumes only this provider's signature.
                    const auto opening = current.offset;
                    for (std::size_t i = 0; i < count; ++i) co_await take();
                    body = add(opening, block_statement{});
                } else {
                    const auto start_locals = local_names.size();
                    if (!instruction_sets.empty()) {
                        for (const auto& parameter : parameters) local_names.push_back(parameter.name.text(source));
                    }
                    if (try_body) body = co_await parse_try(line_mode::statement, try_context::function_body);
                    else body = co_await parse_block();
                    local_names.resize(start_locals);
                }
            }
            returns_callback = outer_callback;
            active_parameter_pack = {};
            sibling_calls = enclosing_calls;
            mark_implicit_calls(implicit_calls);
            active_patterns = {};
            // Count only function returns. Lambdas also have a synthetic
            // return node in this range but bind their results separately.
            const bool yielding = yield_count != prior_yields;
            const bool deduce_result = !yielding && !asynchronous && !return_type && (deferred_result || value_returns != prior_returns);
            function_declaration fn{
                .name = span_of(name),
                .parameters = std::move(parameters),
                .return_type = return_type,
                .implementation = body,

                .declared_pure = pure,
                .inlining = inlining,
                .evaluation = evaluation,
                .unsafe_call = unsafe_call,
                .declared_noexcept = nonthrowing,
                .patterns = std::move(patterns),
                .contracts = std::move(contracts),

                .owner = receiver,
                .receiver_access = access,
                .extension = receiver.length != 0,
                .is_static = is_static,
                .constraint = std::move(constraint),

                .naked = naked,
                .deduce_result = deduce_result,
                .expression_body = expression_body
            };
            fn.deferred_result = deferred_result;
            if (extension_getter) fn.accessor_name = "$get$" + std::string(name.text(source));
            fn.asynchronous = asynchronous;
            fn.yielding = yielding;
            if (yielding && (!return_type || sibling_calls || interface_member || constructor_type.length))
                output.syntax_diagnostics.push_back(output.diagnostic(fn.name, msg::yield_signature));
            if (fn.resumable() && (naked || pure || receiver.length || operator_function || result_reference != borrow_kind::none ||
                evaluation != evaluation_policy::ordinary || inlining != inline_policy::none || fn.contracts.constant_time || fn.contracts.noreturn || fn.contracts.isolated))
                output.syntax_diagnostics.push_back(output.diagnostic(fn.name, yielding ? msg::yield_signature : msg::async_signature));
            if (operator_function) fn.overloaded_operator = name.kind;
            fn.explicit_conversion = explicit_conversion;
            fn.result_reference = result_reference;
            if (constructor_type.length) fn.constructor = parsing_constructor->kind;
            if (destructor) fn.destructor = true;
            co_return add(start, std::move(fn));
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

        parse_task parser::parse_variable(line_mode mode, std::optional<source_span> defer_keyword) {
            const auto keyword = co_await take();
            const bool alias = keyword.kind == identifier || keyword.kind == mut_keyword;
            if (keyword.kind == mut_keyword) co_await take();
            const auto name = co_await expect(identifier, msg::expected_variable_name);
            std::optional<source_span> type;
            bool deferred = false;
            if (current.kind == colon) {
                co_await take();
                deferred = current.kind == identifier && current.text(source) == "defer" && (co_await next_kind()) == identifier;
                if (deferred) co_await take();
                type = co_await parse_path(msg::expected_variable_type);
            }

            co_await expect(equals, msg::expected_initializer);
            if (current.kind == open_brace && type && function_type_spelling(path_name(type->text(source)))) callback_brace = current.offset;
            const auto first = output.tree.nodes.size();
            const bool explicit_defer = current.kind == identifier && current.text(source) == "defer";
            auto initializer = co_await parse_expression(assignment, mode);
            if (defer_keyword && !explicit_defer) initializer = defer_expression(*defer_keyword, first, initializer);
            if (!instruction_sets.empty()) local_names.push_back(name.text(source));
            variable_declaration variable{ keyword.kind, span_of(name), type, initializer };
            variable.explicit_alias = alias;
            variable.deferred = deferred || defer_keyword.has_value();
            if (alias) variable.keyword = keyword.kind == mut_keyword ? var_keyword : val_keyword;
            co_return add(defer_keyword ? defer_keyword->offset : keyword.offset, variable);
        }

        parse_task parser::parse_defer_statement(line_mode mode, bool in_block) {
            if ((co_await next_kind()) != val_keyword) co_return co_await parse_expression_statement(mode, in_block);
            const auto keyword = span_of(co_await take());
            co_return co_await parse_variable(mode, keyword);
        }

        parse_task parser::parse_reference_statement(line_mode mode, bool in_block) {
            if ((current.kind == identifier && (co_await next_kind()) == identifier) || co_await starts_mut_ref())
                co_return co_await parse_variable(mode);
            co_return co_await parse_expression_statement(mode, in_block);
        }

        parse_task parser::parse_annotated_statement(line_mode mode, bool in_block) {
            if (!(co_await starts_shutup()))
                co_return co_await parse_expression_statement(mode, in_block);
            auto annotations = co_await parse_annotations();
            const auto statement = co_await parse_statement(mode, in_block);
            take_shutup(annotations, output.tree[statement].span);
            if (!annotations.empty()) report(msg::annotation_subject);
            co_return statement;
        }

        parse_task parser::parse_statement(line_mode mode, bool in_block) {
            if (current.kind == open_bracket) return parse_annotated_statement(mode, in_block);
            if (current.kind == identifier && current.text(source) == "yield") return parse_yield();
            if (current.kind == identifier && current.text(source) == "defer") return parse_defer_statement(mode, in_block);
            if (current.kind == mut_keyword || (current.kind == identifier && current.text(source) == "ref"))
                return parse_reference_statement(mode, in_block);
            switch (current.kind) {
                case constexpr_keyword: return parse_local_constant(mode);
                case unsafe_keyword: return parse_unsafe_statement(mode, in_block);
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
                case try_keyword: return parse_try(mode, try_context::statement);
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

        parse_task parser::parse_unsafe_statement(line_mode mode, bool in_block) {
            if ((co_await next_kind()) != open_brace) co_return co_await parse_expression_statement(mode, in_block);
            co_await take();
            ++unsafe_depth;
            const auto block = co_await parse_block();
            --unsafe_depth;
            output.tree.nodes[block.index].unsafe_prefix = true;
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
                annotation_group annotations;
                if (current.kind == open_bracket && (co_await starts_shutup()))
                    annotations = co_await parse_annotations();
                const auto start = current.offset;
                // Preserve expression forms in result position, including nested closures.
                if ((current.kind == val_keyword || current.kind == var_keyword) && starts_pattern(co_await next_kind())) {
                    co_await parse_binding(block.statements);
                } else if (closure && current.kind == open_brace) {
                    co_await take();
                    if (co_await starts_binding_list()) {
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
                    output_bindings outputs;
                    const auto enclosing = std::exchange(pending_outputs, current.kind == identifier ? &outputs : nullptr);
                    node_id statement;
                    if (current.kind == if_keyword) statement = co_await parse_if(&outputs);
                    else statement = co_await parse_statement(line_mode::statement, true);
                    pending_outputs = enclosing;
                    for (const auto& binding : outputs) block.statements.push_back(binding.storage);
                    block.statements.push_back(statement);
                    if (!outputs.empty()) {
                        auto& syntax = output.tree.mutable_node(statement).value;
                        if (const auto* guard = std::get_if<if_statement>(&syntax)) {
                            auto term = guard->condition;
                            while (const auto* group = std::get_if<parenthesized_expression>(&output.tree[term].value)) term = group->expression;
                            append_output_names(block, std::get<unary_expression>(output.tree[term].value).operand, outputs);
                        } else if (auto* effect = std::get_if<expression_statement>(&syntax)) {
                            effect->declares_arguments = true;
                            append_output_names(block, effect->expression, outputs);
                        } else output.syntax_diagnostics.push_back(output.diagnostic(outputs.front().name, msg::argument_scope));
                    }
                }
                if (!annotations.empty()) {
                    take_shutup(annotations, {start, previous_end > start ? previous_end - start : 0});
                    if (!annotations.empty()) report(msg::annotation_subject);
                }
                if (current.offset == start) {
                    co_await take();
                    continue;
                }
                require_separator();
            }
            if (closure && !block.statements.empty()) {
                // Only the final if/else supplies a value. Earlier conditionals
                // and guard clauses retain their ordinary statement semantics.
                auto& last = block.statements.back();
                const auto& statement = output.tree[last];
                const auto* branch = std::get_if<if_statement>(&statement.value);
                if (branch && branch->else_branch && !branch->constant_begin) {
                    const auto start = statement.span.offset;
                    const auto result = add(start, control_expression{ last, control_kind::block });
                    last = add(start, expression_statement{ result });
                }
            }
            co_await expect(close_brace, msg::expected_block_end);
            local_names.resize(start_locals);
            co_return add(opening, std::move(block));
        }

        parse_task parser::parse_output_argument() {
            const auto keyword = co_await take();
            const auto name = span_of(co_await expect(identifier, msg::expected_variable_name));
            std::optional<source_span> type;
            if (current.kind == colon) {
                co_await take();
                type = co_await parse_path(msg::expected_variable_type);
            }
            if (!pending_outputs) {
                output.syntax_diagnostics.push_back(output.diagnostic(name, msg::argument_scope));
                co_return implicit_reference(name);
            }
            for (const auto& previous : *pending_outputs) {
                if (previous.name.text(source) == name.text(source))
                    output.syntax_diagnostics.push_back(output.diagnostic(name, msg::binding_duplicate_name));
            }
            // The space between the keyword and identifier makes this storage
            // unnameable. Only the success branch introduces the source name.
            const source_span hidden{ keyword.offset, name.offset + name.length - keyword.offset };
            const auto initial = add(keyword.offset, literal_expression{ std::uint64_t{} });
            variable_declaration local{ var_keyword, hidden, type, initial };
            local.argument_storage = true;
            const auto storage = add(keyword.offset, local);
            const auto argument = implicit_reference(hidden);
            std::get<name_expression>(output.tree.nodes[argument.index].value).declared_argument = true;
            pending_outputs->push_back({ storage, argument, name, keyword.kind });
            co_return argument;
        }

        void parser::append_output_names(block_statement& body, node_id condition, const output_bindings& outputs) {
            // Every declaration must participate in the successful call. A
            // short-circuit alternative or an unevaluated lambda can skip it.
            std::vector<node_id> pending{ condition };
            std::set<std::size_t> arguments;
            while (!pending.empty()) {
                const auto id = pending.back();
                pending.pop_back();
                const auto& syntax = output.tree[id].value;
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) pending.push_back(group->expression);
                else if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    for (const auto arg : call->arguments) {
                        arguments.insert(arg.index);
                        pending.push_back(arg);
                    }
                }
            }
            for (const auto& binding : outputs) {
                if (!arguments.contains(binding.argument.index))
                    output.syntax_diagnostics.push_back(output.diagnostic(binding.name, msg::argument_scope));
                const auto input = implicit_reference(output.tree[binding.argument].span);
                body.statements.push_back(add(binding.name.offset, variable_declaration{ binding.keyword, binding.name, {}, input }));
            }
        }

        parse_task parser::parse_success_body(node_id condition, const output_bindings& outputs) {
            block_statement body;
            append_output_names(body, condition, outputs);
            const auto statement = co_await parse_control_body();
            body.statements.push_back(statement);
            co_return add(output.tree[condition].span.offset, std::move(body));
        }

        // Only a definite transfer proves that a failed guard cannot reach
        // the next statement. Other failures need an explicit success branch.
        bool exits_block(const syntax_tree& tree, node_id id) {
            while (const auto* block = std::get_if<block_statement>(&tree[id].value)) {
                if (block->statements.empty()) return false;
                id = block->statements.back();
            }
            const auto& value = tree[id].value;
            return std::holds_alternative<return_statement>(value) || std::holds_alternative<throw_statement>(value) ||
                   std::holds_alternative<break_statement>(value) || std::holds_alternative<continue_statement>(value);
        }

        // A condition binding is a one-arm match. Save the input before
        // introducing any names, even when the source shadows a binding.
        parse_task parser::parse_condition_binding(token keyword, match_form form, line_mode mode) {
            const auto subject = span_of(co_await take());
            const auto start_locals = local_names.size();
            std::optional<variant_pattern> pattern;
            source_span name{};
            const auto marker = co_await take();
            if ((co_await next_kind()) == dot) {
                pattern = co_await parse_variant_pattern(marker);
            } else name = span_of(co_await expect(identifier, msg::expected_variable_name));
            co_await expect(equals, msg::expected_initializer);
            const auto input = co_await parse_expression(assignment, line_mode::parenthesized);
            co_await expect(close_parenthesis, msg::expected_expression_end);
            variable_declaration saved{ val_keyword, subject, {}, input };
            saved.match_subject = true;
            match_statement selection{ form, add(keyword.offset, std::move(saved)), {}, {} };
            match_arm arm{};
            if (pattern) arm.tests.push_back(variant_test(subject, arm, *pattern));
            else {
                const auto reference = implicit_reference(subject);
                const auto empty = add(name.offset, null_expression{});
                arm.tests.push_back(add(name.offset, binary_expression{ reference, bang_equals, empty, name }));
                unary_expression projection{ unwrap, implicit_reference(subject), name };
                projection.case_projection = true;
                const auto payload = add(name.offset, std::move(projection));
                arm.bindings.push_back(add(name.offset, variable_declaration{ val_keyword, name, {}, payload }));
                if (!instruction_sets.empty()) local_names.push_back(name.text(source));
            }
            if (form == match_form::statement) arm.body = co_await parse_control_body();
            else if (current.kind == open_brace) arm.body = co_await parse_value_block();
            else arm.body = co_await parse_expression(assignment, mode);
            local_names.resize(start_locals);
            selection.arms.push_back(std::move(arm));
            if (keyword.kind == while_keyword) {
                selection.fallback = add(previous_end, break_statement{});
                const auto body = add(keyword.offset, std::move(selection));
                const auto repeat = add(previous_end, literal_expression{ true });
                co_return add(keyword.offset, while_statement{ repeat, body });
            }
            if (form == match_form::value) {
                co_await expect(else_keyword, msg::expected_value_else);
                if (current.kind == open_brace) selection.fallback = co_await parse_value_block();
                else selection.fallback = co_await parse_expression(assignment, mode);
            } else {
                if (previous_kind != semicolon && current.kind == semicolon) co_await take();
                if (current.kind == else_keyword && !((co_await next_kind()) == minus && !lookahead.empty() &&
                    source.substr(lookahead.front().offset).starts_with("->"))) {
                    co_await take();
                    selection.fallback = co_await parse_control_body();
                } else selection.fallback = add(previous_end, block_statement{});
            }
            co_return add(keyword.offset, std::move(selection));
        }

        parse_task parser::parse_if(output_bindings* guard_outputs) {
            const auto keyword = co_await take();
            if (current.kind == open_parenthesis && (co_await next_kind()) == val_keyword)
                co_return co_await parse_condition_binding(keyword, match_form::statement, line_mode::statement);
            std::optional<node_id> constant_begin;
            if (current.kind == constexpr_keyword) {
                constant_begin = node_id{ output.tree.nodes.size() };
                co_await take();
            }
            output_bindings outputs;
            const auto enclosing = std::exchange(pending_outputs, constant_begin ? nullptr : &outputs);
            const auto condition = co_await parse_expression(assignment, line_mode::condition);
            pending_outputs = enclosing;
            std::optional<node_id> negated;
            if (!outputs.empty()) {
                auto term = condition;
                while (const auto* group = std::get_if<parenthesized_expression>(&output.tree[term].value)) term = group->expression;
                if (const auto* op = std::get_if<unary_expression>(&output.tree[term].value); op && op->operation == bang)
                    negated = op->operand;
            }
            node_id then_branch;
            if (outputs.empty() || negated) then_branch = co_await parse_control_body();
            else then_branch = co_await parse_success_body(condition, outputs);
            if (previous_kind != semicolon && current.kind == semicolon) co_await take();
            std::optional<node_id> else_branch;
            // An unbraced if can end immediately before a match's 'else ->'.
            if (current.kind == else_keyword && !((co_await next_kind()) == minus && !lookahead.empty() &&
                source.substr(lookahead.front().offset).starts_with("->"))) {
                co_await take();
                if (negated) else_branch = co_await parse_success_body(*negated, outputs);
                else else_branch = co_await parse_control_body();
            }
            const auto branch = add(keyword.offset, if_statement{ condition, then_branch, else_branch, constant_begin });
            if (outputs.empty()) co_return branch;
            if (negated && !else_branch) {
                if (guard_outputs && exits_block(output.tree, then_branch)) {
                    *guard_outputs = std::move(outputs);
                    co_return branch;
                }
                output.syntax_diagnostics.push_back(output.diagnostic(outputs.front().name, msg::argument_scope));
            }
            block_statement scope;
            for (const auto& binding : outputs) scope.statements.push_back(binding.storage);
            scope.statements.push_back(branch);
            co_return add(keyword.offset, std::move(scope));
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
            if (current.kind != range_closed && current.kind != range_until) {
                binary_expression test{ reference, double_equals, label, site };
                test.match_label = true;
                co_return add(site.offset, test);
            }

            const auto delimiter = co_await take();
            const auto lower = add(site.offset, binary_expression{ reference, greater_equals, label, site });
            const auto second = implicit_reference(subject);
            const auto end = co_await parse_expression(assignment, line_mode::match_label);
            const auto upper = add(output.tree[end].span.offset, binary_expression{
                second, delimiter.kind == range_closed ? less_equals : less, end, output.tree[end].span });
            co_return add(site.offset, binary_expression{ lower, double_ampersand, upper, span_of(delimiter) });
        }

        parser_task<parser::variant_pattern> parser::parse_variant_pattern(token keyword) {
            const auto first = co_await expect(identifier, msg::expected_enum_name);
            auto separator = co_await expect(dot, msg::expected_member);
            auto member = co_await expect(identifier, msg::expected_enumerator);
            while (current.kind == dot) {
                separator = co_await take();
                member = co_await expect(identifier, msg::expected_enumerator);
            }
            std::vector<source_span> names;
            co_await expect(open_parenthesis, msg::expected_parameters);
            while (current.kind != close_parenthesis && current.kind != end_of_file) {
                names.push_back(span_of(co_await expect(identifier, msg::expected_variable_name)));
                if (current.kind != comma) break;
                co_await take();
            }
            co_await expect(close_parenthesis, msg::expected_parameters_end);
            co_return variant_pattern{ keyword, first, separator, member, std::move(names) };
        }

        node_id parser::variant_test(source_span subject, match_arm& arm, const variant_pattern& pattern) {
            const auto& [keyword, first, separator, member, names] = pattern;
            const auto reference = implicit_reference(subject);
            const source_span owner{ first.offset, separator.offset - first.offset };
            const auto label = add(first.offset, qualified_name_expression{
                owner, separator.offset, span_of(member), false, names.size() });
            binary_expression test{ reference, double_equals, label, span_of(member) };
            test.match_label = true;
            const auto comparison = add(keyword.offset, test);
            add_case_receiver(subject, span_of(member), arm);
            for (std::size_t i = 0; i < names.size(); ++i) {
                if (names[i].text(source) == "_") continue;
                unary_expression field{ dot, implicit_reference({ member.offset, 0 }), span_of(member) };
                field.payload_index = i;
                const auto value = add(names[i].offset, field);
                variable_declaration binding{ val_keyword, names[i], {}, value };
                binding.explicit_alias = true;
                arm.bindings.push_back(add(names[i].offset, std::move(binding)));
                if (!instruction_sets.empty()) local_names.push_back(names[i].text(source));
            }
            return comparison;
        }

        parser_task<bool> parser::parse_pattern(binding_pattern& pattern, std::set<std::string_view>& names) {
            const auto opening = co_await take();
            const bool named = opening.kind != open_parenthesis;
            // A diagnosed legacy match arm still consumes its closing brace
            // so the arrow and body remain in the same arm during recovery.
            const auto closing = opening.kind == open_brace ? close_brace : named ? close_bracket : close_parenthesis;
            std::set<std::string_view> fields;
            do {
                auto& item = pattern.children.emplace_back();
                if (named) {
                    const auto field = co_await expect(identifier, msg::binding_name);
                    if (!field.length) co_return false;
                    item.field = span_of(field);
                    if (!fields.insert(field.text(source)).second)
                        output.syntax_diagnostics.push_back(output.diagnostic(item.field, msg::binding_duplicate_field));
                    if (current.kind == colon) co_await take();
                    else item.span = item.field;
                }
                if (!item.span.length && starts_pattern(current.kind)) {
                    if (!(co_await parse_pattern(item, names))) co_return false;
                } else {
                    if (!item.span.length) item.span = span_of(co_await expect(identifier, msg::binding_name));
                    if (!item.span.length) co_return false;
                    const auto name = item.span.text(source);
                    if (name != "_" && !names.insert(name).second)
                        output.syntax_diagnostics.push_back(output.diagnostic(item.span, msg::binding_duplicate_name));
                }
                if (current.kind != comma) break;
                co_await take();
            } while (current.kind != closing);
            const auto end = co_await expect(closing, named ? msg::expected_subscript_end : msg::expected_expression_end);
            pattern.span = { opening.offset, previous_end - opening.offset };
            co_return end.length != 0;
        }

        // Project paths from one saved value. Intermediate records need neither
        // a copy nor a local of their own, even for a mixed nested pattern.
        void parser::append_bindings(const binding_pattern& pattern, source_span subject, token_kind kind, std::vector<node_id>& statements) {
            std::vector<unary_expression> path;
            auto visit = [&](auto& self, const binding_pattern& group) -> void {
                for (std::size_t i = 0; i < group.children.size(); ++i) {
                    const auto& item = group.children[i];
                    unary_expression field{ dot, {}, item.field.length ? item.field : item.span };
                    field.named_binding = item.field.length != 0;
                    field.binding_index = i;
                    if (!field.named_binding) field.binding_arity = group.children.size();
                    path.push_back(field);
                    if (!item.children.empty()) self(self, item);
                    else {
                        auto input = implicit_reference(subject);
                        for (auto step : path) {
                            step.operand = input;
                            input = add(step.operator_span.offset, step);
                            output.tree.nodes[input.index].span = step.operator_span;
                        }
                        variable_declaration local{ kind, item.span, {}, input };
                        local.ignored_binding = item.span.text(source) == "_";
                        const auto id = add(item.span.offset, local);
                        output.tree.nodes[id.index].span = item.span;
                        statements.push_back(id);
                        if (!instruction_sets.empty() && !local.ignored_binding) local_names.push_back(item.span.text(source));
                    }
                    path.pop_back();
                }
            };
            visit(visit, pattern);
        }

        parser_task<bool> parser::parse_binding(std::vector<node_id>& statements) {
            const auto keyword = co_await take();
            binding_pattern pattern;
            std::set<std::string_view> names;
            if (!(co_await parse_pattern(pattern, names))) co_return false;
            co_await expect(equals, msg::expected_initializer);
            const auto input = co_await parse_expression();
            variable_declaration saved{ val_keyword, pattern.span, {}, input };
            saved.binding_source = true;
            statements.push_back(add(keyword.offset, saved));
            append_bindings(pattern, pattern.span, keyword.kind, statements);
            auto& last = output.tree.nodes[statements.back().index];
            std::get<variable_declaration>(last.value).ends_binding = true;
            co_return true;
        }

        parser_task<bool> parser::parse_match_arm(match_statement& selection, source_span subject) {
            const bool iteration = selection.form == match_form::iteration;
            const auto locals = local_names.size();
            const bool fallback = current.kind == else_keyword;
            match_arm arm{};
            std::vector<std::pair<node_id, node_id>> calls;
            auto* enclosing_calls = sibling_calls;
            if (fallback) {
                co_await take();
            } else {
                if (current.kind == val_keyword) {
                    if (!selection.subject) {
                        report(msg::match_field_subject);
                        co_return false;
                    }
                    if (iteration) arm.pattern = span_of(current);
                    if ((co_await next_kind()) == identifier) {
                        const auto marker = co_await take();
                        const auto pattern = co_await parse_variant_pattern(marker);
                        arm.tests.push_back(variant_test(subject, arm, pattern));
                    } else {
                        co_await take();
                        if (current.kind == open_brace) report(msg::binding_braces);
                        else if (!starts_pattern(current.kind)) {
                            report(msg::binding_pattern);
                            co_return false;
                        }
                        binding_pattern pattern;
                        std::set<std::string_view> names;
                        if (!(co_await parse_pattern(pattern, names))) co_return false;
                        arm.pattern = pattern.span;
                        append_bindings(pattern, subject, val_keyword, arm.bindings);
                    }
                } else {
                    arm.tests.push_back(co_await parse_match_test(subject));
                    while (current.kind == comma) {
                        co_await take();
                        arm.tests.push_back(co_await parse_match_test(subject));
                    }
                }
                if (selection.subject && arm.tests.size() == 1) {
                    const auto* test = std::get_if<binary_expression>(&output.tree[arm.tests.front()].value);
                    if (test && test->match_label) {
                        const auto* label = std::get_if<qualified_name_expression>(&output.tree[test->right].value);
                        if (label && arm.bindings.empty()) add_case_receiver(subject, label->member, arm);
                        if (label) sibling_calls = &calls;
                    }
                }
                if (current.kind == if_keyword) {
                    co_await take();
                    arm.guard = co_await parse_expression(assignment, line_mode::match_label);
                }
            }
            if (!iteration) {
                const auto dash = co_await expect(minus, msg::match_arrow);
                const auto tip = co_await expect(greater, msg::match_arrow);
                if (tip.length && tip.offset != dash.offset + dash.length)
                    report(msg::match_arrow, syntax_diagnostic::expected_token{greater, {dash.offset + dash.length, tip.offset - dash.offset - dash.length + 1}});
            } else {
                if (current.kind != identifier || current.text(source) != "in") report(msg::binding_in);
                else co_await take();
                co_await expect(close_parenthesis, msg::expected_for_end);
            }
            if (selection.form == match_form::statement || iteration) arm.body = co_await parse_control_body();
            else if (current.kind == open_brace) arm.body = co_await parse_value_block();
            else arm.body = co_await parse_expression();
            sibling_calls = enclosing_calls;
            for (const auto [call, argument] : calls) {
                auto& invocation = std::get<call_expression>(output.tree.nodes[call.index].value);
                output.tree.nodes[argument.index].value = name_expression{};
                invocation.implicit_receiver = argument;
            }
            local_names.resize(locals);
            if (fallback && !iteration) selection.fallback = arm.body;
            else selection.arms.push_back(std::move(arm));
            co_return true;
        }

        parse_task parser::parse_match(match_form form) {
            const auto keyword = co_await take();
            match_statement selection{ form, {}, {}, {} };
            source_span subject{};
            if (current.kind == open_parenthesis) {
                // '(' cannot name a source variable. Binding determines whether
                // the saved subject is an existing place or a new temporary.
                subject = span_of(co_await take());
                const auto input = co_await parse_expression(assignment, line_mode::parenthesized);
                co_await expect(close_parenthesis, msg::expected_expression_end);
                variable_declaration saved{ val_keyword, subject, {}, input };
                saved.match_subject = true;
                selection.subject = add(keyword.offset, std::move(saved));
            }
            co_await expect(open_brace, msg::expected_block);
            while (current.kind != close_brace && current.kind != end_of_file) {
                if (current.kind == semicolon) {
                    co_await take();
                    continue;
                }
                if (selection.has_total_arm()) report(msg::match_else_last);
                const auto start = current.offset;
                if (!(co_await parse_match_arm(selection, subject))) break;
                if (current.offset == start) break;
                require_separator();
            }
            if (selection.arms.empty() && !selection.fallback) {
                if (form == match_form::statement) report(msg::match_empty, syntax_diagnostic::correction::empty_match);
                else report(msg::match_empty);
            }
            co_await expect(close_brace, msg::expected_block_end);
            co_return add(keyword.offset, std::move(selection));
        }

        parse_task parser::parse_while() {
            const auto keyword = co_await take();
            if (current.kind == open_parenthesis && (co_await next_kind()) == val_keyword)
                co_return co_await parse_condition_binding(keyword, match_form::statement, line_mode::statement);
            output_bindings outputs;
            const auto enclosing = std::exchange(pending_outputs, &outputs);
            const auto condition = co_await parse_expression(assignment, line_mode::condition);
            pending_outputs = enclosing;
            if (outputs.empty()) {
                const auto body = co_await parse_control_body();
                co_return add(keyword.offset, while_statement{ condition, body });
            }
            const auto body = co_await parse_success_body(condition, outputs);

            // Recreate storage before each attempt, including after continue.
            block_statement iteration;
            for (const auto& binding : outputs) iteration.statements.push_back(binding.storage);
            const auto stop = add(previous_end, break_statement{});
            iteration.statements.push_back(add(keyword.offset, if_statement{ condition, body, stop }));
            const auto repeat = add(previous_end, literal_expression{ true });
            const auto block = add(keyword.offset, std::move(iteration));
            co_return add(keyword.offset, while_statement{ repeat, block });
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
            report(message, syntax_diagnostic::expected_token{semicolon, span_of(current)});
            return take();
        }

        // Only commit to a contextual modifier when a binding and its delimiter follow.
        // In particular, "move in xs" still binds an element named move.
        parser_task<parser::iteration_access> parser::iteration_prefix(bool callback) {
            if (!machine_tokens.empty()) co_return iteration_access::value;
            const bool writable = current.kind == mut_keyword;
            const auto prefix = current.text(source);
            if (!writable && (current.kind != identifier || (prefix != "ref" && prefix != "move"))) co_return iteration_access::value;
            const auto end = previous_end;
            const auto kind = previous_kind;
            const auto first = co_await take();
            token second{};
            const bool valid = !writable || (current.kind == identifier && current.text(source) == "ref");
            if (valid && writable) second = co_await take();
            if (valid && current.kind == identifier) {
                const auto delimiter = co_await next_kind();
                bool matches = !callback && delimiter == identifier && lookahead.front().text(source) == "in";
                if (callback && delimiter == minus) {
                    const auto name_end = previous_end;
                    const auto name = co_await take();
                    matches = (co_await next_kind()) == greater;
                    lookahead.push_front(current);
                    current = name;
                    previous_end = name_end;
                    previous_kind = identifier;
                }
                if (matches)
                    co_return writable ? iteration_access::write : prefix == "move" ? iteration_access::consume : iteration_access::read;
            }
            lookahead.push_front(current);
            if (valid && writable) lookahead.push_front(second);
            current = first;
            previous_end = end;
            previous_kind = kind;
            co_return iteration_access::value;
        }

        parse_task parser::parse_for() {
            const auto keyword = co_await take();
            const bool expand = current.kind == constexpr_keyword;
            source_span await_modifier{};
            if (expand) co_await take();
            else if (current.kind == identifier && current.text(source) == "await") await_modifier = span_of(co_await take());
            const auto start_locals = local_names.size();
            const bool matching = current.kind == identifier && current.text(source) == "match";
            if (matching) co_await take();
            const auto opening = co_await expect(open_parenthesis, msg::expected_for_header);
            if (matching) {
                // The AST is in evaluation order. Defer the arm until the
                // source and the current element have been parsed.
                std::vector<token> labels;
                int depth = 0;
                while (current.kind != end_of_file) {
                    if (!depth && current.kind == identifier && current.text(source) == "in" &&
                        !labels.empty() && previous_kind != dot) break;
                    if (current.kind == open_parenthesis || current.kind == open_bracket || current.kind == open_brace) ++depth;
                    if (current.kind == close_parenthesis || current.kind == close_bracket || current.kind == close_brace) {
                        if (!depth) break;
                        --depth;
                    }
                    labels.push_back(co_await take());
                }
                if (current.kind != identifier || current.text(source) != "in") {
                    report(msg::binding_in);
                    if (current.kind == close_parenthesis) co_await take();
                    co_return add(keyword.offset, block_statement{});
                }
                const source_span hidden{ opening.offset, previous_end - opening.offset };
                labels.push_back(co_await take());
                co_return co_await parse_iteration(span_of(keyword), { hidden, nullptr, &labels }, expand, await_modifier, iteration_access::value);
            }
            const auto access = expand ? iteration_access::value : co_await iteration_prefix(false);
            const bool structured = starts_pattern(current.kind) && (co_await starts_binding_list(true));
            if (structured || (current.kind == identifier && (co_await next_kind()) == identifier &&
                (machine_tokens.empty() ? lookahead.front() : machine_tokens.front()).text(source) == "in")) {
                binding_pattern pattern;
                source_span element;
                if (structured) {
                    std::set<std::string_view> names;
                    if (!(co_await parse_pattern(pattern, names))) co_return add(keyword.offset, block_statement{});
                    element = pattern.span;
                } else element = span_of(co_await take());
                if (current.kind != identifier || current.text(source) != "in") report(msg::binding_in, syntax_diagnostic::correction::binding_in);
                else co_await take();
                const auto* fields = structured ? &pattern : nullptr;
                co_return co_await parse_iteration(span_of(keyword), { element, fields }, expand, await_modifier, access);
            }
            if (expand) report(msg::constant_sequence);
            if (await_modifier.length) report(msg::async_iteration);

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

        parse_task parser::parse_iteration_body(iteration_binding binding) {
            const auto element = binding.element;
            const auto* pattern = binding.fields;
            if (binding.labels) {
                // The element and the match subject use distinct private
                // spellings. Keep the subject a read-only alias.
                const source_span subject{ element.offset, 1 };
                variable_declaration saved{ val_keyword, subject, {}, implicit_reference(element) };
                saved.explicit_alias = true;
                saved.match_subject = true;
                match_statement selection{ match_form::iteration, add(element.offset, saved), {}, {} };
                const auto& labels = *binding.labels;
                lookahead.push_front(current);
                lookahead.insert(lookahead.begin(), labels.begin() + 1, labels.end());
                current = labels.front();
                previous_end = element.offset + 1;
                previous_kind = open_parenthesis;
                if (!(co_await parse_match_arm(selection, subject))) co_return add(element.offset, block_statement{});
                selection.fallback = add(previous_end, block_statement{});
                co_return add(element.offset, std::move(selection));
            }
            co_await expect(close_parenthesis, msg::expected_for_end);
            const auto start_locals = local_names.size();
            block_statement visit;
            if (pattern) append_bindings(*pattern, element, val_keyword, visit.statements);
            else if (!instruction_sets.empty()) local_names.push_back(element.text(source));
            const auto body = co_await parse_control_body();
            local_names.resize(start_locals);
            if (!pattern) co_return body;
            visit.statements.push_back(body);
            co_return add(element.offset, std::move(visit));
        }

        parse_task parser::parse_iteration(source_span keyword, iteration_binding binding, bool expand, source_span await_modifier, iteration_access access) {
            const auto element = binding.element;
            const bool asynchronous = await_modifier.length != 0;
            if (!asynchronous && access == iteration_access::value && current.kind == identifier && !active_patterns.empty() && active_patterns.back().pack &&
                (current.text(source) == active_patterns.back().spelling.text(source) || current.text(source) == active_parameter_pack) &&
                (co_await next_kind()) == close_parenthesis) {
                const auto pack = co_await take();
                const auto body = co_await parse_iteration_body(binding);
                co_return add(keyword.offset, pack_iteration{ element, span_of(pack), body });
            }
            const auto input = co_await parse_expression(assignment, line_mode::parenthesized);
            if (expand) {
                std::optional<node_id> limit;
                const bool inclusive = current.kind == range_closed;
                if (inclusive || current.kind == range_until) {
                    co_await take();
                    limit = co_await parse_expression(assignment, line_mode::parenthesized);
                }
                const auto body = co_await parse_iteration_body(binding);
                co_return add(keyword.offset, pack_iteration{ element, {}, body, input, limit, inclusive });
            }
            if (current.kind == range_until || current.kind == range_closed) {
                if (asynchronous) report(msg::async_iteration);
                if (access != iteration_access::value) report(msg::invalid_borrow);
                co_return co_await parse_range_iteration(keyword, binding, input);
            }

            co_return co_await iterator_loop(keyword, binding, await_modifier, access, input, false);
        }

        parse_task parser::iterator_loop(source_span keyword, iteration_binding binding, source_span await_modifier, iteration_access access, node_id input, bool callback) {
            const auto element = binding.element;
            const bool asynchronous = await_modifier.length != 0;
            // The cursor lives in its own block so nested traversals can
            // use the same private binding site.
            auto invoke = [&](node_id receiver, std::string_view member) {
                call_expression call{ keyword, { receiver }, instruction_kind::none, 0, {}, true };
                call.protocol_member = member;
                call.iteration_call = true;
                return add(keyword.offset, std::move(call));
            };
            block_statement scope;
            if (output.tree[input].move_prefix) {
                const auto owner = output.tree[input].span;
                // Include the opening delimiter so the name cannot shadow a source identifier.
                const source_span hidden{ keyword.offset, element.offset - keyword.offset };
                scope.statements.push_back(add(owner.offset, variable_declaration{ val_keyword, hidden, {}, input }));
                input = implicit_reference(hidden);
            }
            const bool consume = access == iteration_access::consume;
            const bool borrowed = access == iteration_access::read || access == iteration_access::write;
            const auto factory = consume ? "move_iterator" : borrowed ? "ref_iterator" : "iterator";
            const auto start = invoke(input, asynchronous ? (consume ? "async_move_iterator" : "async_iterator") : factory);
            const auto local = add(keyword.offset, variable_declaration{ var_keyword, keyword, {}, start });
            auto condition = invoke(implicit_reference(keyword), asynchronous ? "has_next_async" : "has_next");
            if (asynchronous) condition = add(await_modifier.offset, unary_expression{ await_expression, condition, await_modifier });
            const bool write = access == iteration_access::write;
            const bool read = access == iteration_access::read;
            const auto next = invoke(implicit_reference(keyword), write ? "next_mut" : read ? "next_ref" : "next");
            variable_declaration value{ write ? var_keyword : val_keyword, element, {}, next };
            value.explicit_alias = read || write;
            const auto item = add(element.offset, value);
            const auto body = callback ? co_await parse_block_contents(keyword.offset) : co_await parse_iteration_body(binding);
            const auto visit = add(keyword.offset, block_statement{ { item, body } });
            const auto loop = add(keyword.offset, while_statement{ condition, visit });
            scope.statements.push_back(local);
            scope.statements.push_back(loop);
            co_return add(keyword.offset, std::move(scope));
        }

        parse_task parser::parse_range_iteration(source_span keyword, iteration_binding binding, node_id first) {
            const auto element = binding.element;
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
            const auto body = co_await parse_iteration_body(binding);
            const auto visit = add(element.offset, block_statement{ { item, body } });
            co_return add(keyword.offset, for_statement{ initializer, condition, update, visit, false, last });
        }

        parse_task parser::parse_loop_jump() {
            const auto keyword = co_await take();
            if (keyword.kind == break_keyword) {
                std::optional<node_id> result;
                if (!line_break_before_current() && !ends_transfer()) result = co_await parse_expression();
                co_return add(keyword.offset, break_statement{ result });
            }
            co_return add(keyword.offset, continue_statement{});
        }

        parse_task parser::parse_yield() {
            if (constant_blocks || constructor_body || machine_body) report(msg::yield_signature);
            const auto keyword = co_await take();
            ++yield_count;
            const bool empty = ends_transfer() || line_break_before_current();
            // Keep the ordinary expression traversal for effect and lifetime analysis.
            const auto operand = empty ? add(keyword.offset, literal_expression{ false }) : co_await parse_expression();
            const auto point = add(keyword.offset, unary_expression{ empty ? yield_pause : yield_value, operand, span_of(keyword) });
            co_return add(keyword.offset, expression_statement{ point });
        }

        parse_task parser::parse_return() {
            if (constant_blocks) report(msg::constant_escape);
            const auto keyword = co_await take();
            const bool empty = ends_transfer() || line_break_before_current();
            if (constructor_body) {
                // A normal early exit publishes the same receiver as falling
                // through. A delegated constructor has already published it.
                source_span receiver{ keyword.offset, 0 };
                if (!empty) {
                    if (current.text(source) != "this") {
                        report(msg::constructor_return);
                        co_return co_await parse_return_value(keyword.offset);
                    }
                    receiver = span_of(co_await take());
                }
                const bool delegated = parsing_constructor && parsing_constructor->delegation && !parsing_constructor->super;
                co_return add(keyword.offset, return_statement{ implicit_reference(receiver), !delegated });
            }
            if (empty) co_return add(keyword.offset, return_statement{});
            co_return co_await parse_return_value(keyword.offset);
        }

        parse_task parser::parse_return_value(std::size_t start) {
            ++value_returns;
            if (current.kind == open_brace && returns_callback) callback_brace = current.offset;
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
            const auto open = co_await expect(open_brace, msg::expected_block);
            const auto body = co_await parse_block_contents(open.offset, true);
            auto& nodes = output.tree.nodes;
            const auto& statements = std::get<block_statement>(nodes[body.index].value).statements;
            // Keep the simple expression form free of an extra scope/CFG.
            if (statements.size() == 1 && statements.front().index + 1 == body.index) {
                if (const auto* expr = std::get_if<expression_statement>(&nodes[statements.front().index].value); expr && !expr->discarded) {
                    const auto result = expr->expression;
                    nodes.resize(body.index - 1);
                    co_return result;
                }
            }
            co_return add(open.offset, control_expression{ body, control_kind::block });
        }

        parse_task parser::parse_try(line_mode mode, try_context context) {
            if (context == try_context::statement) {
                const auto next = co_await next_kind();
                if (next != open_brace) co_return co_await parse_expression_statement(mode, false);
            }
            const auto keyword = co_await take();
            const auto start = keyword.offset;
            const bool statement = context != try_context::expression;
            try_expression attempt{ statement ? try_kind::statement : try_kind::value, {}, {} };
            if (current.kind != open_brace && context != try_context::function_body) {
                const auto kind = current.kind;
                if (kind == bang || kind == question) co_await take();
                const auto operand = co_await parse_expression(prefix, mode);
                auto& nodes = output.tree.nodes;
                nodes[operand.index].checked_prefix = true;
                auto inner = operand;
                while (const auto* group = std::get_if<parenthesized_expression>(&nodes[inner.index].value))
                    inner = group->expression;
                nodes[inner.index].checked_prefix = true;
                if (kind == bang || kind == question)
                    co_return add(start, try_expression{ kind == bang ? try_kind::forced : try_kind::optional, operand, {} });
                if (current.kind != catch_keyword) co_return operand;
                attempt.body = operand;
            } else if (statement) attempt.body = co_await parse_block();
            else attempt.body = co_await parse_value_block();
            // With no handlers a function propagates normally. Keep the
            // prefix in the body span for source edits and template previews.
            if (context == try_context::function_body && current.kind != catch_keyword) {
                output.tree.nodes[attempt.body.index].span = { start, previous_end - start };
                co_return attempt.body;
            }
            if (current.kind != catch_keyword) report(msg::expected_catch);
            bool catch_all = false;
            while (current.kind == catch_keyword) {
                if (catch_all) report(msg::catch_after_all);
                catch_all = true;
                const auto site = span_of(co_await take());
                exception_handler handler{};
                handler.catch_site = site;
                const auto start_locals = local_names.size();
                if (current.kind == open_parenthesis) {
                    co_await take();
                    const auto first = co_await expect(identifier, msg::expected_handler);
                    if (current.kind == colon || current.kind == close_parenthesis) {
                        std::optional<source_span> type;
                        if (current.kind == colon) {
                            co_await take();
                            type = co_await parse_path(msg::expected_variable_type, false);
                            catch_all = type->text(source) == "exception";
                        }
                        const auto type_site = type.value_or(source_span{ first.offset, 0 });
                        handler.pattern = add(type_site.offset, caught_value{ type_site });
                        handler.binding = add(first.offset, variable_declaration{ val_keyword, span_of(first), type, *handler.pattern });
                        if (!instruction_sets.empty()) local_names.push_back(first.text(source));
                    } else {
                        auto head = first;
                        for (;;) {
                            auto qualifier = span_of(head);
                            auto separator = co_await expect(dot, msg::expected_member);
                            auto member = co_await expect(identifier, msg::expected_member);
                            while (current.kind == dot) {
                                qualifier.length = previous_end - head.offset;
                                separator = co_await take();
                                member = co_await expect(identifier, msg::expected_member);
                            }
                            const auto id = add(head.offset, qualified_name_expression{ qualifier, separator.offset, span_of(member) });
                            if (!handler.pattern) handler.pattern = id;
                            else handler.alternatives.push_back(id);
                            if (current.kind != comma) break;
                            co_await take();
                            head = co_await expect(identifier, msg::expected_handler);
                        }
                        catch_all = false;
                    }
                    co_await expect(close_parenthesis, msg::expected_expression_end);
                }
                if (current.kind == if_keyword) {
                    co_await take();
                    catch_all = false;
                    if (statement) {
                        const auto original = add(site.offset, caught_value{ {site.offset, 0} });
                        handler.saved = add(site.offset, variable_declaration{ val_keyword, site, {}, original });
                        handler.resume = implicit_reference(site);
                    }
                    handler.guard = co_await parse_expression(assignment, line_mode::condition);
                }
                if (statement) handler.body = co_await parse_block();
                else if (current.kind == open_brace) handler.body = co_await parse_value_block();
                else handler.body = co_await parse_expression(assignment, mode);
                local_names.resize(start_locals);
                attempt.handlers.push_back(handler);
            }
            const auto result = add(start, std::move(attempt));
            if (context == try_context::function_body) co_return add(start, block_statement{ { result } });
            co_return result;
        }

        parser_task<bool> parser::read_instruction(assembly_expression& code) {
            if (code.bound_operands || current.kind != identifier) co_return false;
            const auto name = current.text(source);
            const bool align_code = name == "code_align";
            const bool label = name == "label" || align_code;
            auto candidate = [&](instruction_set target) {
                if (!code.instructions.empty() && target != code.target) return false;
                if (align_code) return native_instructions(target);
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
                output.syntax_diagnostics.push_back(output.diagnostic(instruction.span, message));
            };
            if (ambiguous) diagnose(msg::instruction_ambiguous);
            if (constant_blocks) diagnose(msg::instruction_context);
            if (!instruction_operands(*selected, operands, source, instruction.operands) ||
                (label && (operands.size() != 1 || operands.front().kind != (align_code ? number : identifier)))) diagnose(msg::instruction_syntax);
            code.target = *selected;
            code.bound_operands = bound;
            code.instructions.push_back(std::move(instruction));
            code.terminates = ends_sequence(code.target, mnemonic);
            co_return true;
        }

        parse_task parser::parse_expression_statement(line_mode mode, bool in_block) {
            if (co_await starts_match()) co_return co_await parse_match(match_form::statement);
            const auto start = current.offset;
            if (!machine_body && current.kind == identifier && (current.text(source) == "sayswho" || current.text(source) == "proveit") && (co_await next_kind()) == open_parenthesis) {
                const auto kind = current.text(source) == "proveit" ? unevaluated_expression::prove : unevaluated_expression::explain;
                co_await take();
                co_await take();
                source_span property{};
                if (current.kind == identifier && current.text(source) == "monotonic" && (co_await next_kind()) == open_parenthesis) {
                    property = {current.offset, current.length};
                    co_await take();
                    co_await take();
                }
                const auto operand = co_await parse_expression(assignment, line_mode::parenthesized);
                if (property.length) co_await expect(close_parenthesis, msg::expected_expression_end);
                std::optional<node_id> message;
                if (kind == unevaluated_expression::prove && current.kind == comma) {
                    co_await take();
                    message = co_await parse_expression(assignment, line_mode::parenthesized);
                }
                co_await expect(close_parenthesis, msg::expected_expression_end);
                const auto query = add(start, unevaluated_expression{operand, kind, property, message});
                co_return add(start, expression_statement{query, false, true});
            }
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

                case double_pipe: return disjunction;
                case double_ampersand: return conjunction;
                case token_kind::pipe: return bitwise_or;
                case hat: return bitwise_xor;
                case ampersand: return bitwise_and;

                case double_equals:
                case bang_equals: return equality;
                case less:
                case less_equals:
                case greater:
                case greater_equals:
                case three_way: return comparison;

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

        // Split the parsed expression at its root. Ordinary locals sequence the
        // eager inputs, and a concrete zero-argument closure owns the operation.
        // Keep both regions in postorder so template copies and nested closures
        // use the same binding and lifetime machinery as handwritten code.
        node_id parser::defer_expression(source_span keyword, std::size_t first, node_id operand) {
            auto& nodes = output.tree.nodes;
            auto root = operand;
            while (const auto* group = std::get_if<parenthesized_expression>(&nodes[root.index].value))
                root = group->expression;
            const auto& operation = nodes[root.index].value;
            std::vector<node_id> inputs;
            auto capture = [&](node_id input) {
                const auto& syntax = nodes[input.index];
                // Keep contextual literals in their original destination.
                if (std::holds_alternative<literal_expression>(syntax.value) || std::holds_alternative<null_expression>(syntax.value) ||
                    std::holds_alternative<lambda_expression>(syntax.value) || syntax.ref_prefix) return;
                if (const auto* path = std::get_if<qualified_name_expression>(&syntax.value); path && path->contextual_enum()) return;
                inputs.push_back(input);
            };
            if (const auto* call = std::get_if<call_expression>(&operation)) {
                for (auto input : call->arguments) {
                    // A dotted prefix can still resolve to a namespace or type.
                    const auto& value = nodes[input.index].value;
                    if (call->method && input.index == call->arguments.front().index &&
                        (std::holds_alternative<name_expression>(value) || std::holds_alternative<qualified_name_expression>(value) ||
                         (std::holds_alternative<unary_expression>(value) && std::get<unary_expression>(value).path_prefix))) continue;
                    capture(input);
                }
            } else if (const auto* binary = std::get_if<binary_expression>(&operation)) {
                capture(binary->left);
                if (binary->operation != double_ampersand && binary->operation != double_pipe && binary->operation != coalesce)
                    capture(binary->right);
            } else if (const auto* match = std::get_if<match_statement>(&operation)) {
                if (match->subject) capture(std::get<variable_declaration>(nodes[match->subject->index].value).initializer);
                else if (match->arms.size() == 1 && match->arms.front().tests.size() == 1) capture(match->arms.front().tests.front());
            } else if (const auto* update = std::get_if<assignment_expression>(&operation)) {
                const auto& target = nodes[update->target.index].value;
                if (std::holds_alternative<subscript_expression>(target) || std::holds_alternative<unary_expression>(target))
                    visit_children(target, capture);
                if (!update->conditional_write) capture(update->value);
            } else if (const auto* chain = std::get_if<unary_expression>(&operation); chain && chain->operation == safe_chain) {
                // Only the receiver preceding the first ?. or ?[ is strict.
                std::optional<node_id> receiver;
                auto cursor = chain->operand;
                for (;;) {
                    const auto& part = nodes[cursor.index].value;
                    if (const auto* unary = std::get_if<unary_expression>(&part)) {
                        if (unary->operation == safe_unwrap) receiver = unary->operand;
                        cursor = unary->operand;
                    } else if (const auto* call = std::get_if<call_expression>(&part); call && (call->method || call->invoke_value) && !call->arguments.empty())
                        cursor = call->arguments.front();
                    else if (const auto* index = std::get_if<subscript_expression>(&part)) cursor = index->array;
                    else if (const auto* write = std::get_if<assignment_expression>(&part)) cursor = write->target;
                    else break;
                }
                if (receiver) capture(*receiver);
            } else if (std::holds_alternative<unary_expression>(operation) || std::holds_alternative<subscript_expression>(operation) ||
                       std::holds_alternative<array_expression>(operation)) {
                visit_children(operation, capture);
            }

            // A placeholder for an implicit receiver is connected only after
            // all sibling methods have been parsed. Include it in the subtree.
            std::map<std::size_t, node_id> receivers;
            if (sibling_calls)
                for (auto [call, receiver] : *sibling_calls)
                    if (call.index >= first) receivers.emplace(call.index, receiver);
            std::vector<syntax_node> original(std::make_move_iterator(nodes.begin() + first), std::make_move_iterator(nodes.end()));
            nodes.resize(first);
            std::vector<node_id> relocated(original.size());
            std::vector<bool> eager(original.size());
            auto remap = [&](node_id& id) {
                if (id.index >= first) id = relocated[id.index - first];
            };
            auto append = [&](std::size_t i) {
                auto& syntax = original[i];
                visit_children(syntax.value, remap);
                relocated[i] = {nodes.size()};
                nodes.push_back(std::move(syntax));
            };
            std::vector<node_id> statements;
            for (auto input : inputs) {
                const auto last = input.index - first;
                auto begin = last;
                for (auto i = last + 1; i > begin;) {
                    --i;
                    if (auto it = receivers.find(i + first); it != receivers.end()) begin = std::min(begin, it->second.index - first);
                    visit_children(original[i].value, [&](node_id child) {
                        if (child.index >= first) begin = std::min(begin, child.index - first);
                    });
                }
                const auto span = original[last].span;
                for (auto i = begin; i <= last; ++i) {
                    eager[i] = true;
                    append(i);
                }
                variable_declaration local{val_keyword, span, {}, relocated[last]};
                local.deferred_input = input.index + 1;
                statements.push_back(add(span.offset, local));
                nodes.back().span = span;
            }
            const auto body_first = nodes.size();
            for (auto input : inputs) {
                const auto i = input.index - first;
                name_expression read;
                read.deferred_input = input.index + 1;
                relocated[i] = add(original[i].span.offset, read);
                nodes.back().span = original[i].span;
            }
            for (std::size_t i = 0; i < original.size(); ++i)
                if (!eager[i]) append(i);
            if (sibling_calls) {
                // Calls recorded by the enclosing member refer to the original
                // operation, even when its value is read through a hidden local.
                for (std::size_t i = 0; i < inputs.size(); ++i)
                    relocated[inputs[i].index - first] = std::get<variable_declaration>(nodes[statements[i].index].value).initializer;
                for (auto& [call, receiver] : *sibling_calls) {
                    remap(call);
                    remap(receiver);
                }
            }
            const auto result = add(keyword.offset, return_statement{relocated[operand.index - first]});
            const auto body = add(keyword.offset, block_statement{{result}});
            const auto count = nodes.size() - body_first;
            function_declaration function{keyword, {}, {}, body};
            function.contracts.file_private = true;
            function.is_lambda = true;
            function.expression_body = true;
            const auto declaration = add(keyword.offset, std::move(function));
            const auto delayed = add(keyword.offset, lambda_expression{declaration, body, count, false, true});
            statements.push_back(add(keyword.offset, expression_statement{delayed}));
            const auto block = add(keyword.offset, block_statement{std::move(statements)});
            return add(keyword.offset, control_expression{block, control_kind::block});
        }

        parse_task parser::parse_expression(int minimum_precedence, line_mode mode, bool fallback_operand) {
            // Only the outer condition reserves a following brace for its body.
            // Grouped expressions and call arguments can still take closures.
            struct condition_scope {
                bool& active;
                bool saved;
                ~condition_scope() { active = saved; }
            } scope{ condition_body, std::exchange(condition_body, mode == line_mode::condition) };
            const auto start = current.offset;
            node_id left;
            if (current.kind == identifier && current.text(source) == "defer") {
                const auto keyword = span_of(co_await take());
                const auto first = output.tree.nodes.size();
                const auto operand = co_await parse_expression(assignment, mode, fallback_operand);
                co_return defer_expression(keyword, first, operand);
            }
            if (current.kind == identifier && current.text(source) == "await" &&
                ((co_await next_kind()) == identifier || (co_await next_kind()) == open_parenthesis || (co_await next_kind()) == for_keyword || next_is_global())) {
                const auto keyword = co_await take();
                const auto operand = co_await parse_expression(prefix, mode);
                left = add(start, unary_expression{ token_kind::await_expression, operand, span_of(keyword) });
            } else if (current.kind == identifier && (current.text(source) == "move" || current.text(source) == "ref") &&
                ((co_await next_kind()) == identifier || next_is_global())) {
                const auto marker = co_await take();
                left = co_await parse_expression(prefix, mode);
                auto& input = output.tree.nodes[left.index];
                if (marker.text(source) == "move") input.move_prefix = true;
                else input.ref_prefix = true;
            } else if (current.kind == unsafe_keyword) {
                co_await take();
                // Postfix operations belong to the operand. Restore the
                // enclosing permission before parsing any infix operator.
                ++unsafe_depth;
                left = co_await parse_expression(prefix, mode);
                --unsafe_depth;
                output.tree.nodes[left.index].unsafe_prefix = true;
            } else if (current.kind == try_keyword) {
                left = co_await parse_try(mode, try_context::expression);
            } else if (co_await doubled_sign()) {
                const auto operation = co_await take();
                co_await take();
                left = increment(start, operation, co_await parse_expression(prefix, mode), false);
            } else if (is_prefix_operator(current.kind)) {
                const auto operation = co_await take();
                const auto operand = co_await parse_expression(prefix, mode);
                left = add(start, unary_expression{ operation.kind, operand, span_of(operation) });
            } else {
                left = co_await parse_primary(mode);
                // A named ?.() is resolved as a function value or a dynamic
                // import during binding. Its suffix belongs to this chain.
                const auto* primary = std::get_if<call_expression>(&output.tree[left].value);
                bool safe = primary && primary->optional_import;
                while (current.kind == dot || (current.kind == question && ((co_await next_kind()) == dot || (co_await next_kind()) == open_bracket)) || ((current.kind == open_bracket || current.kind == open_parenthesis ||
                       (current.kind == bang && (co_await next_kind()) == bang)) &&
                       (mode == line_mode::parenthesized || !line_break_before_current()))) {
                    // A separated [shutup(...)] starts the unbraced body. Keep xs[shutup(i)] as indexing.
                    if (mode == line_mode::condition && current.kind == open_bracket && previous_end < current.offset && (co_await starts_shutup())) break;
                    if (current.kind == question) {
                        const auto op = co_await take();
                        safe = true;
                        left = add(start, unary_expression{ safe_unwrap, left, span_of(op) });
                        if (current.kind == dot && (co_await next_kind()) == open_parenthesis) co_await take();
                    }
                    if (current.kind == bang) {
                        const auto op = co_await take();
                        co_await take();
                        output.has_exception_syntax = true;
                        left = add(start, unary_expression{ unwrap, left, { op.offset, previous_end - op.offset } });
                        continue;
                    }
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
                        if (!machine_body && (current.kind == open_parenthesis || trailing_lambda())) {
                            left = co_await parse_method(start, left, span, std::move(templates));
                            continue;
                        }
                        left = add(start, unary_expression{ dot, left, span });
                        continue;
                    }
                    const auto bracket = co_await take();
                    const auto begin = co_await parse_expression(assignment, line_mode::parenthesized);
                    if (current.kind != range_until && current.kind != range_closed) {
                        subscript_expression item{ left, begin };
                        item.site = span_of(bracket);
                        while (current.kind == comma) {
                            co_await take();
                            item.additional.push_back(co_await parse_expression(assignment, line_mode::parenthesized));
                        }
                        co_await expect(close_bracket, msg::expected_subscript_end);
                        left = add(start, std::move(item));
                        continue;
                    }
                    const bool inclusive = (co_await take()).kind == range_closed;
                    const auto end = co_await parse_expression(assignment, line_mode::parenthesized);
                    co_await expect(close_bracket, msg::expected_bit_end);
                    left = add(start, unary_expression{ open_bracket, left, span_of(bracket), bit_interval{ begin, end, inclusive } });
                }
                if (!line_break_before_current() && (co_await doubled_sign())) {
                    const auto operation = co_await take();
                    co_await take();
                    left = increment(start, operation, left, true);
                }
                if (safe) left = add(start, unary_expression{ safe_chain, left });
            }

            while (true) {
                auto level = infix_precedence(current.kind);
                if (current.kind == question) level = (co_await next_kind()) == colon && !next_is_global() ? fallback_precedence : conditional;
                if (current.kind == identifier && current.text(source) == "as") level = conversion;
                const bool negated = current.kind == bang && (co_await next_kind()) == identifier && !lookahead.empty() &&
                    lookahead.front().text(source) == "is";
                const bool test = negated || (current.kind == identifier && current.text(source) == "is");
                if (test) level = comparison;
                if (mode == line_mode::match_label && current.kind == minus && (co_await next_kind()) == greater)
                    co_return left;
                if (mode == line_mode::alias_argument && (current.kind == greater || current.kind == shift_right || current.kind == greater_equals))
                    co_return left;
                if ((level < minimum_precedence && !(fallback_operand && level == assignment)) || (mode == line_mode::template_argument && current.kind == greater)) {
                    co_return left;
                }

                if ((mode == line_mode::statement || mode == line_mode::condition) && current.kind != double_ampersand && current.kind != double_pipe && line_break_before_current()) {
                    co_return left;
                }

                if (level == conversion || test) {
                    if (negated) co_await take();
                    co_await take();
                    const bool checked = !test && current.kind == question;
                    if (checked) co_await take();
                    const auto target = co_await parse_path(msg::expected_native_name, true, nullptr, true);
                    unary_expression cast{ open_parenthesis, left, target };
                    cast.cast = negated ? cast_kind::negated_test : test ? cast_kind::test : checked ? cast_kind::checked : cast_kind::convert;
                    left = add(start, std::move(cast));
                    continue;
                }
                if (current.kind == question) {
                    const auto op = co_await take();
                    if (level == fallback_precedence) {
                        co_await take();
                        const auto end = previous_end;
                        const auto right = co_await parse_expression(fallback_precedence, mode, true);
                        left = add(start, binary_expression{ left, coalesce, right, { op.offset, end - op.offset } });
                    } else {
                        const auto yes = co_await parse_expression(assignment, mode);
                        co_await expect(colon, msg::expected_ternary_colon);
                        const auto no = co_await parse_expression(assignment, mode);
                        left = add(start, match_statement{ match_form::value, {}, { { { left }, {}, {}, yes } }, no });
                    }
                    continue;
                }

                // Machine bodies can also assign through a writable record field.
                if (level == assignment) {
                    const auto [location, safe] = assignment_target(left);
                    left = location;
                    const bool field = std::holds_alternative<qualified_name_expression>(output.tree[left].value);
                    const auto& target = output.tree[left].value;
                    const auto* unary = std::get_if<unary_expression>(&target);
                    if (!field && !std::holds_alternative<name_expression>(target) && !std::holds_alternative<call_expression>(target) &&
                        !std::holds_alternative<subscript_expression>(target) && !(unary && (unary->operation == star || unary->operation == dot || unary->interval))) {
                        report(msg::expected_target);
                    }
                    const auto operation = co_await take();
                    const auto value = co_await parse_expression(assignment, mode);
                    if (operation.kind == equals) {
                        output.tree.nodes[left.index].simple_assignment_target = true;
                        if (auto* subscript = std::get_if<subscript_expression>(&output.tree.nodes[left.index].value))
                            subscript->assignment_target = true;
                    }
                    assignment_expression update{ left, operation.kind, value, span_of(operation) };
                    update.conditional_write = safe;
                    if (operation.kind != equals) update.compound_call = add(start, error_expression{});
                    left = add(start, std::move(update));
                    if (safe) left = add(start, unary_expression{ safe_chain, left });
                } else {
                    const auto operation = co_await take();
                    const auto right = co_await parse_expression(level == fallback_precedence ? level : level + 1, mode);
                    left = add(start, binary_expression{ left, operation.kind, right, span_of(operation) });
                }
            }
        }

        parse_task parser::parse_primary(line_mode mode) {
            const auto start = current.offset;
            switch (current.kind) {
                case dot: {
                    co_await take();
                    const auto member = co_await expect(identifier, msg::expected_enumerator);
                    co_return add(start, qualified_name_expression{ {}, start, span_of(member) });
                }
                case colon: {
                    if (!source.substr(start).starts_with("::")) {
                        report(msg::expected_expression);
                        co_return add(start, error_expression{});
                    }
                    co_await take();
                    co_await take();
                    const auto name = co_await parse_path(msg::expected_function_name, false);
                    if (!name.length) co_return add(start, error_expression{});
                    // A rooted path is a single lookup, never a chain of receivers.
                    auto arguments = co_await parse_call_templates(false);
                    if (!arguments.empty() || trailing_lambda() ||
                        (current.kind == open_parenthesis && ((mode != line_mode::statement && mode != line_mode::condition) || !line_break_before_current()))) {
                        call_expression call{ name, {}, instruction_kind::none, 0, std::move(arguments) };
                        call.global = true;
                        co_return co_await parse_arguments(start, std::move(call));
                    }
                    co_return add(name.offset, name_expression{ .global = true });
                }
                case while_keyword:
                case for_keyword: {
                    const auto loop = current.kind == while_keyword ? co_await parse_while() : co_await parse_for();
                    co_return add(start, control_expression{ loop, control_kind::loop });
                }
                case do_keyword: {
                    co_await take();
                    const auto open = co_await expect(open_brace, msg::expected_block);
                    const auto body = co_await parse_block_contents(open.offset, true);
                    if (current.kind != while_keyword) co_return add(start, control_expression{ body, control_kind::block });
                    co_await take();
                    const auto condition = co_await parse_expression();
                    const auto loop = add(start, do_while_statement{ body, condition });
                    co_return add(start, control_expression{ loop, control_kind::loop });
                }
                case throw_keyword: case return_keyword: case break_keyword: case continue_keyword: {
                    node_id transfer;
                    if (current.kind == throw_keyword) transfer = co_await parse_throw();
                    else if (current.kind == return_keyword) transfer = co_await parse_return();
                    else transfer = co_await parse_loop_jump();
                    co_return add(start, control_expression{ transfer, control_kind::transfer });
                }
                case if_keyword: {
                    const auto keyword = co_await take();
                    if (current.kind == open_parenthesis && (co_await next_kind()) == val_keyword)
                        co_return co_await parse_condition_binding(keyword, match_form::value, mode);
                    co_await expect(open_parenthesis, msg::expected_parameters);
                    const auto condition = co_await parse_expression(assignment, line_mode::parenthesized);
                    co_await expect(close_parenthesis, msg::expected_expression_end);
                    const auto yes = current.kind == open_brace ? co_await parse_value_block() : co_await parse_expression(assignment, mode);
                    co_await expect(else_keyword, msg::expected_value_else);
                    const auto no = current.kind == open_brace ? co_await parse_value_block() : co_await parse_expression(assignment, mode);
                    co_return add(start, match_statement{ match_form::value, {}, { { { condition }, {}, {}, yes } }, no });
                }
                case noexcept_keyword: {
                    // Only the expression needs evaluation. A noexcept function
                    // modifier is checked by exception inference alone.
                    output.has_constant_evaluation = true;
                    co_await take();
                    co_await expect(open_parenthesis, msg::expected_parameters);
                    const auto operand = co_await parse_expression(assignment, line_mode::parenthesized);
                    co_await expect(close_parenthesis, msg::expected_expression_end);
                    co_return add(start, unevaluated_expression{ operand });
                }
                case open_brace: {
                    co_await take();
                    if (co_await starts_binding_list()) co_return co_await parse_lambda(start);
                    // A written function type disambiguates the short lambda
                    // from an array literal, even when the arrow is omitted.
                    if (callback_brace == start) co_return co_await parse_lambda(start, false);
                    array_expression array;
                    while (current.kind != close_brace && current.kind != end_of_file) {
                        array.elements.push_back(co_await parse_expression(assignment, line_mode::parenthesized));
                        if (current.kind != comma) break;
                        co_await take();
                    }
                    co_await expect_list_end(msg::expected_array_end, close_brace);
                    co_return add(start, std::move(array));
                }
                case identifier:
                    if (active_property && current.text(source) == "field") {
                        active_property->stored = true;
                        co_await take();
                        co_return add(start, qualified_name_expression{ {}, start, active_property->member.name, false, {}, true });
                    }
                    if (current.text(source) == "match" && (co_await starts_match()))
                        co_return co_await parse_match(match_form::value);
                    if (current.text(source) == "requires" && (co_await next_kind()) == open_brace) {
                        co_await take();
                        auto query = co_await parse_constraint(true);
                        co_return query_node(start, std::move(query));
                    }
                    if (current.text(source) == "null") {
                        co_await take();
                        co_return add(start, null_expression{});
                    }
                    if (current.text(source) == "sizeof" || current.text(source) == "alignof" || current.text(source) == "offsetof" || current.text(source) == "typeof") {
                        const auto op = co_await take();
                        co_await expect(open_parenthesis, msg::expected_parameters);
                        if (op.text(source) != "offsetof" && !machine_body && machine_tokens.empty() && !(co_await layout_type_only())) {
                            const auto operand = co_await parse_expression(assignment, line_mode::parenthesized);
                            co_await expect(close_parenthesis, msg::expected_expression_end);
                            co_return add(start, layout_expression{ {}, op.text(source) == "alignof", {}, operand, op.text(source) == "typeof" });
                        }
                        const auto type = co_await parse_path(msg::expected_variable_type);
                        source_span field{};
                        if (op.text(source) == "offsetof") {
                            co_await expect(comma, msg::offset_field);
                            field = co_await parse_path(msg::offset_field, false);
                        }
                        co_await expect(close_parenthesis, msg::expected_expression_end);
                        co_return add(start, layout_expression{ type, op.text(source) == "alignof", field, {}, op.text(source) == "typeof" });
                    }
                    co_return co_await parse_name_or_call(mode);
                case open_parenthesis: {
                    co_await take();
                    const auto expression = co_await parse_expression(assignment, line_mode::parenthesized);
                    co_await expect(close_parenthesis, msg::expected_expression_end);
                    co_return add(start, parenthesized_expression{ expression });
                }
                case true_keyword:
                case false_keyword: {
                    const auto keyword = co_await take();
                    co_return add_literal(start, literal_expression{ keyword.kind == true_keyword });
                }
                case ellipsis:
                    if (active_patterns.empty() || !active_patterns.back().pack || mode != line_mode::parenthesized)
                        report(msg::fold_invalid);
                    co_await take();
                    co_return add(start, fold_marker{});
                case wide_number:
                    co_await take();
                    co_return add_literal(start, literal_expression{ wide_integer_literal{} });
                case number: {
                    const auto literal = co_await take();
                    co_return add_literal(start, literal_expression{ literal.integer_value });
                }
                case floating_number: {
                    const auto literal = co_await take();
                    if (literal.text(source).ends_with('f') || literal.text(source).ends_with('F'))
                        co_return add_literal(start, literal_expression{ static_cast<float>(literal.floating_value) });
                    co_return add_literal(start, literal_expression{ literal.floating_value });
                }
                case character_literal: {
                    const auto literal = co_await take();
                    const auto spelling = literal.text(source);
                    const auto quote = spelling.find('\'');
                    const auto width = spelling.front() == 'U' ? 32u : quote == 1 ? 16u : 8u;
                    const auto contents = spelling.substr(quote + 1, spelling.size() - quote - 2);
                    const auto unit = decode_character(contents);
                    if (!unit) {
                        auto issue = output.diagnostic(span_of(literal), msg::character_unit);
                        issue.fix = syntax_diagnostic::correction::character_unit;
                        output.syntax_diagnostics.push_back(std::move(issue));
                        co_return add(start, error_expression{});
                    }
                    // A raw hex escape names a code unit. Other spellings must
                    // encode a complete scalar in that single unit.
                    const auto limit = width == 8 && !contents.starts_with("\\x") ? 0x7fu : (std::uint64_t{1} << width) - 1;
                    if (*unit > limit) {
                        auto issue = output.diagnostic(span_of(literal), width == 8 ? msg::character_width8 : msg::character_width16);
                        issue.fix = *unit <= 0xffff ? syntax_diagnostic::correction::character16 : syntax_diagnostic::correction::character32;
                        output.syntax_diagnostics.push_back(std::move(issue));
                        co_return add(start, error_expression{});
                    }
                    co_return add_literal(start, literal_expression{ character_value{ width, *unit } });
                }
                case string_literal: {
                    const auto literal = co_await take();
                    const auto spelling = literal.text(source);
                    const auto quote = spelling.find('"');
                    const bool c_string = spelling.front() == 'c';
                    const auto prefix = spelling.substr(c_string, quote - c_string);
                    const unsigned width = prefix == "U" ? 32 : prefix == "u" ? 16 : 8;
                    std::string decoded, encoded;
                    const auto value = literal.try_string_value(source, decoded);
                    if (!value || (c_string && value->contains('\0'))) {
                        output.syntax_diagnostics.push_back(output.diagnostic(span_of(literal), c_string ? msg::c_string_literal : msg::string_escape));
                        co_return add(start, error_expression{});
                    }
                    const auto bytes = *value;
                    const bool valid = width == 8 ? encode_literal<char>(bytes, encoded) :
                                       width == 16 ? encode_literal<char16_t>(bytes, encoded) : encode_literal<char32_t>(bytes, encoded);
                    if (!valid) {
                        output.syntax_diagnostics.push_back(output.diagnostic(span_of(literal), msg::text_encoding));
                        co_return add(start, error_expression{});
                    }
                    if (c_string) {
                        if (width == 8) encoded.assign(bytes);
                        encoded.append(width / 8, '\0');
                        co_return add_literal(start, literal_expression{ std::move(encoded), width, true });
                    }
                    if (width != 8) co_return add_literal(start, literal_expression{ std::move(encoded), width });
                    if (literal.has_escapes) co_return add_literal(start, literal_expression{ std::move(decoded) });
                    co_return add_literal(start, literal_expression{ source_span{ start + quote + 1, bytes.size() } });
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
            if ((word == "bitint" || word == "ubitint" || word == "bitfloat") && next == open_parenthesis) co_return true;
            if ((lookup_type(word) != type_symbol::error || type_parameter(word)) &&
                (next == close_parenthesis || next == open_bracket || next == question || next == coalesce)) co_return true;
            co_return co_await starts_layout_type();
        }

        parser_task<bool> parser::starts_layout_type() {
            const auto next = co_await next_kind();
            const bool sized_number = next == open_parenthesis && (current.text(source) == "bitint" || current.text(source) == "ubitint" || current.text(source) == "bitfloat");
            if (next != star && next != dot && next != less && next != question && next != coalesce && !sized_number) co_return false;
            const auto end = previous_end;
            const auto kind = previous_kind;
            std::vector<token> scanned;
            scanned.push_back(co_await take());
            if (sized_number) {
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
            // A trailing optional suffix can follow a user-defined type. Leave
            // the question mark of a conditional expression to the expression parser.
            const bool optional = current.kind == question || current.kind == coalesce;
            while (current.kind == question || current.kind == coalesce || current.kind == star) scanned.push_back(co_await take());
            const bool type = !depth && (current.kind == close_parenthesis || current.kind == open_bracket) && (optional || scanned.back().kind == star ||
                scanned.back().kind == greater || scanned.back().kind == shift_right ||
                (scanned.size() >= 2 && scanned.back().text(source) == "view" && scanned[scanned.size() - 2].kind == star));
            lookahead.push_front(current);
            lookahead.insert(lookahead.begin(), scanned.begin() + 1, scanned.end());
            current = scanned.front();
            previous_end = end;
            previous_kind = kind;
            co_return type;
        }

        // Calls need an argument list or trailing closure. Concepts and cast
        // targets can end at '>'. Replay failed lookahead as ordinary operators.
        parser_task<bool> parser::starts_template_arguments(angle_context use) {
            const auto end = previous_end;
            const auto kind = previous_kind;
            std::vector<token> scanned;
            std::vector<std::size_t> split_shifts;
            unsigned parentheses = 0;
            unsigned angles = 0;
            bool call = false;
            while (current.kind != end_of_file && current.kind != semicolon &&
                   current.kind != open_brace && current.kind != close_brace) {
                if (use == angle_context::cast && !parentheses && angles == 1 &&
                    (current.kind == double_ampersand || current.kind == double_pipe)) break;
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
                // The arrow in a function type is two adjacent tokens.
                const bool arrow = current.kind == greater && !scanned.empty() && scanned.back().kind == minus &&
                    scanned.back().offset + scanned.back().length == current.offset;
                if (use == angle_context::cast && !parentheses && angles == 1 &&
                    (current.kind == greater_equals || current.kind == shift_right)) break;
                if (!parentheses && current.kind == greater && !arrow && --angles == 0) {
                    scanned.push_back(co_await take());
                    if (use == angle_context::cast) {
                        call = line_break_before_current() || !starts_cast_operand(current);
                        break;
                    }
                    call = current.kind == open_parenthesis || trailing_lambda() || (use == angle_context::concept_or_call &&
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
                (co_await starts_template_arguments(allow_concept ? angle_context::concept_or_call : angle_context::call))) {
                co_await take();
                for (;;) {
                    // A bare name may denote either a type or a constant. The
                    // binder has both the lexical scope and the primary template.
                    const auto next = lookahead.empty() ? end_of_file : lookahead.front().kind;
                    const auto word = current.text(source);
                    bool type = current.kind == identifier &&
                        (next == comma || next == greater || word == "bitint" || word == "ubitint" || word == "bitfloat" || word == "volatile");
                    if (current.kind == identifier && (next == star || next == dot || next == open_bracket || next == question || next == coalesce)) {
                        auto it = lookahead.begin();
                        while (it != lookahead.end() && it->kind == dot) {
                            ++it;
                            if (it != lookahead.end() && it->kind == identifier) ++it;
                        }
                        while (it != lookahead.end() && (it->kind == star || it->kind == question || it->kind == coalesce ||
                               it->text(source) == "view" || it->text(source) == "volatile")) ++it;
                        type = it != lookahead.end() && (it->kind == comma || it->kind == greater || it->kind == open_bracket);
                    }
                    if (next == less && current.kind == identifier) {
                        unsigned depth = 0;
                        for (auto it = lookahead.begin(); it != lookahead.end(); ++it) {
                            if (it->kind == less) ++depth;
                            if (it->kind == greater && --depth == 0) {
                                ++it;
                                type = it != lookahead.end() && (it->kind == comma || it->kind == greater ||
                                    it->kind == open_bracket || it->kind == star || it->kind == question || it->kind == coalesce);
                                break;
                            }
                        }
                    }
                    if (current.kind == open_parenthesis || current.kind == extern_keyword) type = co_await layout_type_only();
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

        // Look through nested groups before committing to a pattern. This
        // preserves array literals and parenthesized three-part loop initializers.
        parser_task<bool> parser::starts_binding_list(bool iteration) {
            // Register groups replay a private token buffer. Lambda lookahead
            // would put those tokens back into the surrounding source stream.
            if (machine_body || !machine_tokens.empty() || (current.kind != identifier && current.kind != minus && !starts_pattern(current.kind))) co_return false;
            const auto end = previous_end;
            const auto kind = previous_kind;
            std::vector<token> scanned;
            while (current.kind == identifier || starts_pattern(current.kind)) {
                std::size_t depth = 0;
                do {
                    if (starts_pattern(current.kind)) ++depth;
                    else if (current.kind == close_parenthesis || current.kind == close_bracket) --depth;
                    else if (current.kind != identifier && current.kind != colon && current.kind != comma) break;
                    scanned.push_back(co_await take());
                } while (depth);
                if (iteration || depth || current.kind != comma) break;
                scanned.push_back(co_await take());
            }
            bool matches = iteration ? current.kind == identifier : current.kind == colon;
            if (!iteration && current.kind == minus) {
                scanned.push_back(co_await take());
                matches = current.kind == greater;
            }
            lookahead.push_front(current);
            lookahead.insert(lookahead.begin(), scanned.begin() + 1, scanned.end());
            current = scanned.front();
            previous_end = end;
            previous_kind = kind;
            co_return matches;
        }

        parse_task parser::parse_lambda(std::size_t start, bool explicit_parameters, bool trailing) {
            std::vector<parameter> parameters;
            source_span arrow{ start, 1 };
            std::vector<binding_pattern> patterns;
            std::set<std::string_view> bound_names;
            if (explicit_parameters) {
                while (current.kind == identifier || starts_pattern(current.kind)) {
                    source_span name;
                    if (starts_pattern(current.kind)) {
                        auto& pattern = patterns.emplace_back();
                        if (!(co_await parse_pattern(pattern, bound_names))) break;
                        name = pattern.span;
                    } else {
                        name = span_of(co_await take());
                        if (!bound_names.insert(name.text(source)).second && !patterns.empty())
                            output.syntax_diagnostics.push_back(output.diagnostic(name, msg::binding_duplicate_name));
                    }
                    source_span type{ name.offset + name.length, 0 };
                    if (current.kind == colon) {
                        co_await take();
                        type = co_await parse_path(msg::expected_parameter_type);
                    }
                    parameters.push_back({ name, type });
                    if (current.kind != comma) break;
                    co_await take();
                    if (current.kind != identifier && !starts_pattern(current.kind)) report(msg::expected_parameter_name);
                }
                const auto dash = co_await expect(minus, msg::lambda_arrow);
                const auto tip = co_await expect(greater, msg::lambda_arrow);
                if (tip.length && tip.offset != dash.offset + dash.length)
                    report(msg::lambda_arrow, syntax_diagnostic::expected_token{greater, {dash.offset + dash.length, tip.offset - dash.offset - dash.length + 1}});
                arrow = { dash.offset, dash.length + tip.length };
            }
            const auto first = output.tree.nodes.size();
            // A closure can run after its enclosing unsafe scope has ended.
            const auto saved_depth = std::exchange(unsafe_depth, 0u);
            const auto saved_returns = value_returns;
            const auto saved_callback = std::exchange(returns_callback, false);
            const auto saved_yields = yield_count;
            const auto constructing = std::exchange(constructor_body, false);
            // The destination signature determines whether these calls have a receiver.
            std::vector<std::pair<node_id, node_id>> calls;
            auto* outer_calls = std::exchange(sibling_calls, &calls);
            std::vector<node_id> bindings;
            for (const auto& pattern : patterns) append_bindings(pattern, pattern.span, val_keyword, bindings);
            auto block = co_await parse_block_contents(arrow.offset, true);
            if (!bindings.empty()) {
                auto& body = std::get<block_statement>(output.tree.nodes[block.index].value);
                const auto* result = body.statements.size() == 1 ?
                    std::get_if<expression_statement>(&output.tree[body.statements.front()].value) : nullptr;
                const bool inline_expression = trailing && result && !result->discarded && !result->requires_constant;
                body.statements.insert(body.statements.begin(), bindings.begin(), bindings.end());
                // A trailing collection transform expects one expression. Its
                // projections and result execute together on each invocation.
                if (inline_expression) {
                    const auto value = add(arrow.offset, control_expression{ block, control_kind::block });
                    const auto statement = add(arrow.offset, expression_statement{ value });
                    block = add(arrow.offset, block_statement{ { statement } });
                }
            }
            sibling_calls = outer_calls;
            mark_implicit_calls(calls);
            constructor_body = constructing;
            value_returns = saved_returns;
            returns_callback = saved_callback;
            if (yield_count != saved_yields) {
                output.syntax_diagnostics.push_back(output.diagnostic(arrow, msg::yield_signature));
                yield_count = saved_yields;
            }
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
            co_return add(start, lambda_expression{ declaration, block, count, !explicit_parameters });
        }

        void parser::mark_implicit_calls(const std::vector<std::pair<node_id, node_id>>& calls) {
            for (const auto& [call, argument] : calls) {
                auto& invocation = std::get<call_expression>(output.tree.nodes[call.index].value);
                output.tree.nodes[argument.index].value = name_expression{};
                invocation.implicit_receiver = argument;
            }
        }

        parse_task parser::parse_arguments(std::size_t start, call_expression call, bool allow_trailing) {
            if (current.kind == open_parenthesis) {
                co_await take();
                while (current.kind != close_parenthesis && current.kind != end_of_file) {
                    if (current.kind == identifier && (co_await next_kind()) == colon) {
                        call.labels.push_back(span_of(co_await take()));
                        co_await take();
                    } else if (!call.labels.empty()) {
                        report(msg::positional_after_named, syntax_diagnostic::misplaced_argument{call.labels.front()});
                    }
                    node_id argument;
                    if (current.kind == val_keyword || current.kind == var_keyword) argument = co_await parse_output_argument();
                    else {
                        const auto begin = current.offset;
                        argument = co_await parse_expression(assignment, line_mode::parenthesized);
                        if ((current.kind == range_closed || current.kind == range_until) && !output.tree[argument].ref_prefix) {
                            // A range supplies one argument. Keep both operands in source order
                            // and let normal member lookup choose the interval type.
                            const auto separator = co_await take();
                            const auto end = co_await parse_expression(assignment, line_mode::parenthesized);
                            call_expression interval{ span_of(separator), { argument, end }, instruction_kind::none, 0, {}, true };
                            interval.protocol_member = separator.kind == range_closed ? "range_to" : "range_until";
                            argument = add(begin, std::move(interval));
                        }
                    }
                    call.arguments.push_back(argument);
                    const auto* name = std::get_if<name_expression>(&output.tree[argument].value);
                    if (!call.labels.empty() && name && name->expand)
                        report(msg::named_pack, syntax_diagnostic::misplaced_argument{call.labels.front()});
                    if (current.kind != comma) break;
                    co_await take();
                }
                co_await expect_list_end(msg::expected_arguments_end);
            }
            if (allow_trailing && trailing_lambda()) {
                const auto brace = co_await take();
                const bool parameters = co_await starts_binding_list();
                const auto lambda = co_await parse_lambda(brace.offset, parameters, true);
                call.arguments.push_back(lambda);
                call.trailing_lambda = true;
            }
            co_return add(start, std::move(call));
        }

        parse_task parser::parse_method(std::size_t start, node_id receiver, source_span member, std::vector<node_id> templates) {
            if (current.kind == open_brace && templates.empty()) {
                // A short method block may be an inline iteration or a stored
                // closure. Keep the full lambda until the receiver is typed.
                const auto brace = co_await take();
                if (member.text(source) == library_roles::iteration_action) {
                    const auto access = co_await iteration_prefix(true);
                    if (access != iteration_access::value) {
                        const auto element = span_of(co_await take());
                        co_await expect(minus, msg::lambda_arrow);
                        co_await expect(greater, msg::lambda_arrow);
                        const auto loop = co_await iterator_loop(span_of(brace), { element }, {}, access, receiver, true);
                        co_return add(start, control_expression{ loop, control_kind::loop });
                    }
                }
                const bool parameters = co_await starts_binding_list();
                const auto lambda = co_await parse_lambda(brace.offset, parameters, true);
                if (!parameters) {
                    const auto declaration = std::get<lambda_expression>(output.tree[lambda].value).declaration;
                    auto& fn = std::get<function_declaration>(output.tree.nodes[declaration.index].value);
                    if (fn.parameters.empty()) fn.parameters.push_back({ { brace.offset, 0 }, {} });
                }
                call_expression call{ member, { receiver, lambda }, instruction_kind::trailing_block, 0, {}, true };
                call.trailing_lambda = true;
                co_return add(start, std::move(call));
            }
            call_expression call{ member, { receiver }, instruction_kind::none, 0, std::move(templates), true };
            const auto id = co_await parse_arguments(start, std::move(call));
            auto& parsed = std::get<call_expression>(output.tree.nodes[id.index].value);
            if (parsed.trailing_lambda && parsed.instruction == instruction_kind::none && parsed.template_arguments.empty() && parsed.arguments.size() == 2) {
                const auto& lambda = std::get<lambda_expression>(output.tree[parsed.arguments.back()].value);
                auto& fn = std::get<function_declaration>(output.tree.nodes[lambda.declaration.index].value);
                if (lambda.implicit_parameters && fn.parameters.empty()) fn.parameters.push_back({{fn.name.offset, 0}, {}});
                parsed.instruction = instruction_kind::trailing_block;
            }
            co_return id;
        }

        node_id parser::member_receiver(std::size_t start, const qualified_name_expression& qualified, std::vector<qualified_name_expression>& prefixes) {
            node_id receiver;
            if (prefixes.empty()) {
                receiver = add(start, name_expression{});
            } else {
                prefixes.front().path_prefix = true;
                receiver = add(start, prefixes.front());
                for (std::size_t i = 1; i < prefixes.size(); ++i) {
                    output.tree.nodes[receiver.index].span = prefixes[i].qualifier;
                    receiver = add(start, unary_expression{ dot, receiver, prefixes[i].member, {}, true });
                }
            }
            output.tree.nodes[receiver.index].span = qualified.qualifier;
            return receiver;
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
            if (!machine_body && current.kind == identifier && current.text(source) == "is" && !line_break_before_current() &&
                (type_parameter(name.text(source)) || name.text(source) == "Self" || lookup_type(name.text(source)) != type_symbol::error)) {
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
            if (!machine_body && current.kind == less && name.text(source) == "super") {
                const auto receiver = add(first.offset, name_expression{});
                co_await take();
                const auto contract = co_await parse_path(msg::expected_native_name);
                co_await expect(greater, msg::expected_native_name);
                co_await expect(dot, msg::expected_native_name);
                const auto member = span_of(co_await expect(identifier, msg::expected_native_name));
                auto arguments = co_await parse_call_templates(true);
                const auto call = co_await parse_method(first.offset, receiver, member, std::move(arguments));
                if (auto* invocation = std::get_if<call_expression>(&output.tree.nodes[call.index].value)) invocation->super_interface = contract;
                co_return call;
            }
            if (!machine_body && current.kind == open_bracket && (co_await next_kind()) == close_bracket) {
                co_await take();
                co_await take();
                if (current.kind != open_parenthesis) {
                    report(msg::expected_parameters);
                    co_return add(first.offset, name_expression{});
                }
                co_return co_await parse_arguments(first.offset, call_expression{ name, {}, instruction_kind::array_construct }, false);
            }
            const auto before = output.tree.nodes.size();
            auto template_arguments = co_await parse_call_templates(true);
            if (!template_arguments.empty() && current.kind != open_parenthesis && !trailing_lambda()) {
                output.tree.nodes.resize(before);
                auto query = std::make_shared<constraint_expression>();
                query->application = query->span = { first.offset, previous_end - first.offset };
                co_return query_node(first.offset, std::move(query));
            }
            const bool optional = co_await optional_invocation();
            if (optional) {
                co_await take();
                co_await take();
                if (qualified.member.length && current.kind == open_parenthesis) {
                    // Resolve the prefix as a value or a namespace exactly as
                    // for an ordinary call, including nested field paths.
                    const auto receiver = member_receiver(first.offset, qualified, prefixes);
                    const auto id = co_await parse_method(first.offset, receiver, qualified.member, std::move(template_arguments));
                    if (auto* call = std::get_if<call_expression>(&output.tree.nodes[id.index].value)) call->optional_import = true;
                    co_return id;
                }
                call_expression invocation{ name, {}, instruction_kind::none, 0, std::move(template_arguments) };
                invocation.optional_import = true;
                if (current.kind != open_parenthesis) {
                    report(msg::expected_parameters);
                    co_return add(name.offset, std::move(invocation));
                }
                co_return co_await parse_arguments(name.offset, std::move(invocation));
            }
            const bool call = (current.kind == open_parenthesis && (!template_arguments.empty() || (mode != line_mode::statement && mode != line_mode::condition) || !line_break_before_current())) ||
                trailing_lambda();
            auto instruction = emit ? instruction_kind::emit : instruction_kind::none;
            if (call && !machine_body) {
                if (qualified.member.length) {
                    const auto receiver = member_receiver(first.offset, qualified, prefixes);
                    co_return co_await parse_method(first.offset, receiver, qualified.member, std::move(template_arguments));
                } else if (template_arguments.empty() && !qualified.qualifier.length && is_text(lookup_type(name.text(source)))) {
                    instruction = instruction_kind::text_construct;
                }
            }
            if (machine_body && call && qualified.qualifier.text(source) == "target") {
                if (qualified.member.text(source) == "supports") instruction = instruction_kind::supports;
                if (qualified.member.text(source) == "choose") instruction = instruction_kind::choose;
            }
            if (!machine_body && call && !qualified.qualifier.length && template_arguments.empty() && first.text(source) == "is_literal")
                instruction = instruction_kind::literal_query;
            if ((constant_blocks || machine_body) && call && !qualified.qualifier.length && first.text(source) == "assert") {
                instruction = instruction_kind::constant_assertion;
            }
            if (call && !qualified.qualifier.length && (first.text(source) == "__assume" || (first.text(source) == "trustme" && template_arguments.empty()))) {
                instruction = instruction_kind::assume;
            } else if (call && !qualified.qualifier.length && (first.text(source) == "__exclusive" || (first.text(source) == "dibs" && template_arguments.empty()))) {
                instruction = instruction_kind::exclusive;
            } else if (first.text(source).starts_with("__")) {
                if (!qualified.qualifier.length && first.text(source) == "__fence" && call) {
                    instruction = instruction_kind::fence;
                } else if (!qualified.qualifier.length && first.text(source) == "__addressof" && call) {
                    instruction = instruction_kind::object_address;
                } else if (!qualified.qualifier.length && first.text(source) == "__assume_bounds" && call) {
                    instruction = instruction_kind::assume_bounds;
                } else if (!qualified.qualifier.length && first.text(source) == "__readable" && call) {
                    instruction = instruction_kind::readable;
                } else if (!qualified.qualifier.length && first.text(source) == "__writable" && call) {
                    instruction = instruction_kind::writable;
                } else if (!qualified.qualifier.length && first.text(source) == "__aligned" && call) {
                    instruction = instruction_kind::aligned;
                } else if (!qualified.qualifier.length && first.text(source) == "__fault_transfer" && call) {
                    instruction = instruction_kind::fault_transfer;
                } else if (!qualified.qualifier.length && first.text(source) == "__system_error" && call) {
                    instruction = instruction_kind::system_error;
                } else if (!qualified.qualifier.length && (first.text(source) == "__syscall3" || first.text(source) == "__syscall6") && call) {
                    instruction = instruction_kind::native_syscall;
                } else if (!qualified.qualifier.length && first.text(source) == "__entry_address" && call) {
                    instruction = instruction_kind::entry_address;
                } else if (!qualified.qualifier.length && first.text(source) == "__link_address" && call) {
                    instruction = instruction_kind::link_address;
                } else if (!qualified.qualifier.length && first.text(source) == "__fastfail" && call) {
                    instruction = instruction_kind::fastfail;
                } else if (!qualified.qualifier.length && first.text(source) == "__exchange_acquire" && call) {
                    instruction = instruction_kind::exchange_acquire;
                } else if (!qualified.qualifier.length && first.text(source) == "__store_release" && call) {
                    instruction = instruction_kind::store_release;
                } else if (!qualified.qualifier.length && first.text(source) == "__atomic_load" && call) {
                    instruction = instruction_kind::atomic_load;
                } else if (!qualified.qualifier.length && first.text(source) == "__atomic_store" && call) {
                    instruction = instruction_kind::atomic_store;
                } else if (!qualified.qualifier.length && first.text(source) == "__atomic_exchange" && call) {
                    instruction = instruction_kind::atomic_exchange;
                } else if (!qualified.qualifier.length && first.text(source) == "__atomic_compare_exchange" && call) {
                    instruction = instruction_kind::atomic_compare_exchange;
                } else if (!qualified.qualifier.length && first.text(source) == "__atomic_fetch_add" && call) {
                    instruction = instruction_kind::atomic_fetch_add;
                } else if (!qualified.qualifier.length && first.text(source) == "__atomic_fetch_sub" && call) {
                    instruction = instruction_kind::atomic_fetch_sub;
                } else if (!qualified.qualifier.length && first.text(source) == "__atomic_fetch_and" && call) {
                    instruction = instruction_kind::atomic_fetch_and;
                } else if (!qualified.qualifier.length && first.text(source) == "__atomic_fetch_or" && call) {
                    instruction = instruction_kind::atomic_fetch_or;
                } else if (!qualified.qualifier.length && first.text(source) == "__atomic_fetch_xor" && call) {
                    instruction = instruction_kind::atomic_fetch_xor;
                } else {
                    check_reserved_identifier(first);
                }
            }
            if (!call) {
                if (qualified.qualifier.length && std::ranges::any_of(active_patterns, [&](const auto& pattern) {
                    return pattern.value_parameter && pattern.spelling.text(source) == first.text(source);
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

    std::vector<parse_result> parse_members(std::span<const std::string_view> sources, lexer_options options, const member_consumer& on_member, const language_pack& language, const chunk_consumer& on_chunk, const std::function<member_bodies(std::size_t)>& bodies) {
        std::vector<parse_result> results(sources.size());
        std::deque<parser> parsers;
        for (std::size_t index = 0; index < sources.size(); ++index) {
            results[index].language = language;
            parsers.emplace_back(index, sources[index], results[index], on_member, bodies ? bodies(index) : member_bodies{});
        }

        auto consume = [&](std::size_t index, token_cursor& cursor) {
            // Estimate once from the first chunk. Executable code typically
            // builds a node for every one or two tokens. Declaration-heavy
            // headers keep most parameter and field tokens inside one node.
            auto& nodes = results[index].tree.nodes;
            if (!nodes.capacity()) {
                const auto estimate = std::visit([](const auto& chunk) {
                    const auto count = chunk.kinds.size();
                    return std::ranges::contains(chunk.kinds, token_kind::return_keyword) ? count * 3 / 5 : count / 10;
                }, cursor.input_chunk());
                nodes.reserve(std::min<std::size_t>(estimate, 4096));
            }
            if (on_chunk) on_chunk(index, cursor.input_chunk());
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
        auto issue = diagnostic({identifier.offset, identifier.length}, msg::reserved_identifier);
        issue.severity = diagnostic_severity::warning;
        syntax_diagnostics.push_back(std::move(issue));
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
