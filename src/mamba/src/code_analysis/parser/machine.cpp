#include <code_analysis/parser/parser.h>
#include <messages.h>

#include <algorithm>
#include <charconv>
#include <limits>

namespace mamba::machine {
    std::string signature(const instruction& ins) {
        std::string key = ins.id.text;
        for (const auto& arg : ins.operands) key += ":" + arg.type.text;
        return key;
    }

    std::string signature(const hook& member) {
        std::string key = member.id.text;
        for (const auto& arg : member.parameters) key += ":" + arg.type.text;
        return key;
    }

    std::string signature(const hook& hook, const invocation& call) {
        std::string key = call.callee.text;
        for (const auto& arg : call.arguments) {
            const auto param = std::ranges::find_if(hook.parameters, [&](const operand& p) { return p.id.text == arg.text; });
            if (param == hook.parameters.end()) return {};
            key += ":" + param->type.text;
        }
        return key;
    }

    static unsigned unsigned_width(std::string_view type) {
        if (!type.starts_with("uint") || type.size() < 5 || type[4] == '0') return 0;
        unsigned bits = 0;
        const auto end = type.data() + type.size();
        const auto result = std::from_chars(type.data() + 4, end, bits);
        return result.ec == std::errc{} && result.ptr == end && bits <= 65535 ? bits : 0;
    }

    unsigned width(std::string_view type) {
        const auto bits = unsigned_width(type);
        return bits <= 64 ? bits : 0;
    }

    bool starts_declaration(std::string_view source, token first) {
        const auto keyword = first.text(source);
        if (keyword != "architecture" && keyword != "instruction") return false;

        // Keep ordinary top-level calls such as instruction(x) valid.
        auto rest = source.substr(first.offset + first.length);
        rest = rest.substr(0, rest.find_first_of("\r\n"));
        if (keyword == "instruction") {
            const auto open = rest.find_first_not_of(" \t");
            if (open == rest.npos || rest[open] != '(') return false;
            const auto close = rest.find(')');
            if (close == rest.npos) return false;
            rest.remove_prefix(close + 1);
        }
        const auto start = rest.find_first_not_of(" \t");
        if (start == rest.npos) return false;
        const char c = rest[start];
        return c == '_' || ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z');
    }

    namespace {
        class reader {
            parse_result& output;
            std::string_view source;
            std::span<const token> tokens;
            std::size_t index = 0;

            const token& current() const { return tokens[index]; }

            [[noreturn]] void fail(message_id<0> message = msg::machine_syntax) const {
                throw syntax_diagnostic{ { current().offset, current().length }, output.language(message) };
            }

            bool take(std::string_view spelling) {
                if (current().text(source) != spelling) return false;
                ++index;
                return true;
            }

            void expect(std::string_view spelling) {
                if (!take(spelling)) fail();
            }

            void separator() {
                if (take(";") || current().kind == token_kind::close_brace) return;
                const auto& last = tokens[index - 1];
                const auto start = last.offset + last.length;
                if (source.substr(start, current().offset - start).find_first_of("\r\n") == source.npos) fail(msg::expected_separator);
            }

            name identifier() {
                const auto& item = current();
                if (item.kind != token_kind::identifier) fail();
                if (item.text(source).starts_with("__")) output.warn_reserved_identifier(item);
                ++index;
                return { std::string(item.text(source)), { item.offset, item.length } };
            }

            unsigned integer() {
                if (current().kind != token_kind::number || current().integer_value > std::numeric_limits<unsigned>::max()) fail(msg::machine_field);
                return static_cast<unsigned>(tokens[index++].integer_value);
            }

            name operand_type() {
                auto type = identifier();
                if (type.text == "register" && take("[")) {
                    expect("]");
                    type.text = "register[]";
                    type.span.length = tokens[index - 1].offset + 1 - type.span.offset;
                    return type;
                }
                if ((type.text != "ubitint" && type.text != "bitint") || !take("(")) return type;
                const auto digits = current().text(source);
                unsigned width = 0;
                const auto end = digits.data() + digits.size();
                const auto parsed = std::from_chars(digits.data(), end, width);
                if (parsed.ec != std::errc{} || parsed.ptr != end || !width || width > 65535) fail(msg::machine_integer_width);
                ++index;
                expect(")");
                // Keep overload keys identical for equivalent spellings.
                type.text = (type.text == "ubitint" ? "uint" : "int") + std::to_string(width);
                type.span.length = tokens[index - 1].offset + 1 - type.span.offset;
                return type;
            }

            unsigned bits(const name& type, unsigned limit = 64) {
                const auto result = width(type.text);
                if (!result || result > limit) throw syntax_diagnostic{ type.span, output.language(limit == 32 ? msg::machine_width : msg::machine_data_width) };
                return result;
            }

            group parse_group() {
                group result{ identifier() };
                if (take(":")) {
                    expect("register");
                    expect("[");
                    expect("]");
                }
                expect("=");
                unsigned depth = 0;
                while (current().kind != token_kind::end_of_file) {
                    const auto kind = current().kind;
                    if (!depth) {
                        if (kind == token_kind::close_brace || kind == token_kind::semicolon) break;
                        const auto& last = tokens[index - 1];
                        const auto start = last.offset + last.length;
                        if (!result.tokens.empty() && source.substr(start, current().offset - start).find_first_of("\r\n") != source.npos) break;
                    }
                    if (kind == token_kind::open_brace || kind == token_kind::open_parenthesis || kind == token_kind::open_bracket) ++depth;
                    if (kind == token_kind::close_brace || kind == token_kind::close_parenthesis || kind == token_kind::close_bracket) {
                        if (!depth) fail();
                        --depth;
                    }
                    result.tokens.push_back(tokens[index++]);
                }
                result.tokens.push_back({ token_kind::end_of_file, current().offset, 0 });
                return result;
            }

            bit_range parse_bit_range() {
                expect("[");
                const auto begin = integer();
                expect("..<");
                const auto end = integer();
                expect("]");
                return { begin, end };
            }

            std::optional<write_argument> write_mode() {
                if (!take("(")) return {};
                const auto begin = tokens[index - 1].offset + 1;
                auto& span = output.machines.write_arguments.emplace_back(source_span{ begin, 0 });
                write_argument argument;
                unsigned depth = 1;
                unsigned braces = 0;
                for (;;) {
                    span.length = current().offset - begin;
                    const auto kind = current().kind;
                    if (kind == token_kind::end_of_file || (kind == token_kind::close_brace && !braces)) fail(msg::expected_arguments_end);
                    if (kind == token_kind::open_brace) ++braces;
                    if (kind == token_kind::close_brace) --braces;
                    if (kind == token_kind::open_parenthesis) ++depth;
                    if (kind == token_kind::close_parenthesis && --depth == 0) break;
                    argument.tokens.push_back(tokens[index++]);
                }
                argument.tokens.push_back({ token_kind::end_of_file, current().offset, 0 });
                ++index;
                return argument;
            }

            register_declaration parse_register() {
                const auto start = tokens[index - 1].offset;
                auto mode = write_mode();
                register_declaration reg{ identifier() };
                reg.mode = std::move(mode);
                if (take(":")) {
                    if (current().text(source) == "scalable" || current().text(source) == "matrix") {
                        reg.extent = take("scalable") ? register_extent::scalable : register_extent::matrix;
                        if (reg.extent == register_extent::matrix) expect("matrix");
                        expect("(");
                        reg.bits = integer();
                        if (!reg.bits || reg.bits > 65535 || reg.bits % 8) fail(msg::machine_extent);
                        expect(")");
                    } else {
                        const auto type = operand_type();
                        reg.bits = unsigned_width(type.text);
                        if (!reg.bits) throw syntax_diagnostic{ type.span, output.language(msg::machine_integer_width) };
                    }
                } else {
                    expect("=");
                    auto parent = identifier();
                    const auto range = parse_bit_range();
                    reg.alias = slice{ std::move(parent), range.begin, range.end };
                }
                if (take("=")) reg.encoding = integer();
                const auto& last = tokens[index - 1];
                reg.span = { start, last.offset + last.length - start };
                return reg;
            }

            access direction() {
                if (take("in")) return access::input;
                if (take("out")) return access::output;
                if (take("inout")) return access::update;
                if (take("temporary")) return access::temporary;
                fail(msg::machine_direction);
            }

            std::vector<operand> parameters(bool instruction_signature) {
                std::vector<operand> result;
                expect("(");
                if (take(")")) return result;
                do {
                    const bool early = instruction_signature && take("early");
                    const auto access_mode = instruction_signature ? direction() : access::input;
                    if (early && (access_mode == access::input || access_mode == access::temporary)) fail(msg::machine_direction);
                    auto mode = instruction_signature ? write_mode() : std::nullopt;
                    auto id = identifier();
                    expect(":");
                    result.push_back({ std::move(id), operand_type(), access_mode, std::move(mode), early });
                } while (take(","));
                expect(")");
                return result;
            }

            void read_constraint(instruction& ins, std::string_view command) {
                auto first = identifier();
                expect(",");
                if (command == "memory_read" || command == "memory_write") {
                    const bool scalable = take("scalable");
                    if (scalable) expect("(");
                    const auto bytes = integer();
                    if (scalable) expect(")");
                    const auto alignment = take(",") ? integer() : 1;
                    ins.memory.push_back({ std::move(first), bytes, alignment, command == "memory_write", scalable });
                    return;
                }
                auto second = identifier();
                const bool consecutive = command == "consecutive";
                const auto alignment = consecutive && take(",") ? integer() : 1;
                ins.constraints.push_back({ consecutive ? constraint_kind::consecutive : constraint_kind::distinct, std::move(first), std::move(second), alignment });
            }

            void read_body(body& code, instruction* ins = nullptr) {
                if (current().kind != token_kind::open_brace) fail();
                unsigned depth = 0;
                do {
                    if (current().kind == token_kind::end_of_file) fail();
                    const auto command = current().text(source);
                    // These are unconditional interface declarations, independent
                    // of the control flow used to compute the encoding.
                    const bool constraint = command == "distinct" || command == "consecutive" || command == "memory_read" || command == "memory_write";
                    if (ins && depth == 1 && (constraint || command == "read" || command == "invalidate" || command == "push" || command == "pop")) {
                        const auto previous = tokens[index - 1];
                        if (previous.kind != token_kind::open_brace && previous.kind != token_kind::semicolon) {
                            const auto end = previous.offset + previous.length;
                            if (source.substr(end, current().offset - end).find_first_of("\r\n") == source.npos) fail(msg::expected_separator);
                        }
                        ++index;
                        expect("(");
                        if (constraint) {
                            read_constraint(*ins, command);
                        } else if (command == "push" || command == "pop") {
                            ins->stack.push_back({ command == "push", operand_type() });
                        } else {
                            (command == "read" ? ins->reads : ins->invalidates).push_back(identifier());
                        }
                        expect(")");
                        separator();
                        continue;
                    }
                    if (current().kind == token_kind::open_brace) ++depth;
                    if (current().kind == token_kind::close_brace) --depth;
                    code.tokens.push_back(tokens[index++]);
                } while (depth);
                code.tokens.push_back({ token_kind::end_of_file, current().offset, 0 });
            }

            hook parse_hook() {
                const auto start = current().offset;
                bool overrides = false, is_final = false, immediate = false;
                while (current().text(source) == "override" || current().text(source) == "final" || current().kind == token_kind::consteval_keyword) {
                    auto& flag = current().kind == token_kind::consteval_keyword ? immediate : current().text(source) == "override" ? overrides : is_final;
                    if (flag) fail(msg::invalid_function_modifier);
                    flag = true;
                    ++index;
                }
                expect("fun");
                hook result{ identifier(), parameters(false), {}, overrides, is_final };
                if (take(":")) result.result = operand_type();
                if (current().kind == token_kind::open_brace) read_body(result.code);
                result.span = { start, tokens[index - 1].offset + tokens[index - 1].length - start };
                return result;
            }

            void parse_record(architecture& owner) {
                const auto start = tokens[index - 1].offset;
                auto& structure = owner.records.emplace_back();
                structure.id = identifier();
                structure.span = { start, tokens.back().offset - start };
                expect("{");
                while (!take("}")) {
                    const auto begin = current().offset;
                    const bool read_only = take("val");
                    if (!read_only && !take("var")) fail(msg::machine_record_field);
                    auto id = identifier();
                    expect(":");
                    auto type = operand_type();
                    const auto end = type.span.offset + type.span.length;
                    structure.fields.push_back({ std::move(id), std::move(type), read_only, { begin, end - begin } });
                    separator();
                }
                structure.span.length = tokens[index - 1].offset + 1 - start;
            }

            void parse_architecture() {
                // Keep the header and completed hooks available for editor
                // requests while the next hook is still being typed.
                auto& result = output.machines.architectures.emplace_back(architecture{ identifier() });
                result.span = { tokens.front().offset, tokens.back().offset - tokens.front().offset };
                if (take(":")) {
                    if (current().kind != token_kind::identifier) fail(msg::machine_expected_model);
                    result.base = identifier();
                }
                expect("{");
                while (!take("}")) {
                    if (take("struct")) {
                        parse_record(result);
                    } else if (take("register")) {
                        result.registers.push_back(parse_register());
                    } else if (take("val")) {
                        result.groups.push_back(parse_group());
                    } else if (current().text(source) == "operand_stack" || current().text(source) == "local_slots") {
                        const bool stack = take("operand_stack");
                        if (!stack) expect("local_slots");
                        auto& limit = stack ? result.stack_limit : result.local_limit;
                        if (limit) fail();
                        expect("=");
                        limit = integer();
                    } else if (take("address_space")) {
                        auto& space = result.spaces.emplace_back();
                        space.id = identifier();
                        const auto& id = space.id.text;
                        if (id != "program" && id != "data" && id != "stack") fail();
                        auto& size = id == "program" ? result.program_bits : id == "stack" ? result.stack_bits : result.data_bits;
                        if (size) fail();
                        expect(":");
                        space.type = operand_type();
                        size = bits(space.type, id == "program" ? 32 : 64);
                    } else if (current().kind == token_kind::function_keyword || current().kind == token_kind::consteval_keyword || current().text(source) == "override" || current().text(source) == "final") {
                        result.hooks.push_back(parse_hook());
                    } else {
                        fail();
                    }
                    separator();
                }
                result.span = span();
                result.complete = true;
            }

            instruction parse_instruction() {
                expect("(");
                auto target = identifier();
                expect(")");
                instruction result{ std::move(target), identifier() };
                result.operands = parameters(true);
                read_body(result.code, &result);
                result.span = span();
                return result;
            }

            source_span span() const {
                const auto& last = tokens[index - 1];
                return { tokens.front().offset, last.offset + last.length - tokens.front().offset };
            }

        public:
            reader(parse_result& output, std::string_view source, std::span<const token> tokens) :
                output(output), source(source), tokens(tokens) {}

            void parse() {
                if (take("architecture")) {
                    parse_architecture();
                } else {
                    expect("instruction");
                    output.machines.instructions.push_back(parse_instruction());
                }
            }
        };
    }

    namespace {
        const block_statement& statements(const body& code, const syntax_tree& tree) {
            const auto& function = std::get<function_declaration>(tree[*code.function].value);
            return std::get<block_statement>(tree[*function.body()].value);
        }

        const call_expression* direct_call(const syntax_tree& tree, node_id node) {
            const auto* statement = std::get_if<expression_statement>(&tree[node].value);
            return statement ? std::get_if<call_expression>(&tree[statement->expression].value) : nullptr;
        }

        std::optional<unsigned> literal(const syntax_tree& tree, node_id node) {
            const auto* number = std::get_if<literal_expression>(&tree[node].value);
            const auto* n = number ? std::get_if<std::uint64_t>(&number->value) : nullptr;
            if (!n || *n > UINT32_MAX) return {};
            return static_cast<unsigned>(*n);
        }

        // Recognize plain bit layouts for early coverage and overlap checks.
        // Computed encodings are checked against the program word at emission.
        bool fields(const syntax_tree& tree, std::string_view source, node_id node, word& layout) {
            std::vector<node_id> pending{ node };
            while (!pending.empty()) {
                auto id = pending.back();
                pending.pop_back();
                while (auto* group = std::get_if<parenthesized_expression>(&tree[id].value)) id = group->expression;
                if (const auto n = literal(tree, id)) {
                    layout.fixed |= *n;
                    continue;
                }
                field item{};
                if (const auto* binary = std::get_if<binary_expression>(&tree[id].value)) {
                    if (binary->operation == token_kind::pipe) {
                        pending.push_back(binary->left);
                        pending.push_back(binary->right);
                        continue;
                    }
                    if (binary->operation != token_kind::shift_left) return false;
                    const auto shift = literal(tree, binary->right);
                    if (!shift) return false;
                    item.shift = *shift;
                    item.placement = id;
                    id = binary->left;
                }
                if (const auto* unary = std::get_if<unary_expression>(&tree[id].value)) {
                    if (!unary->interval) return false;
                    const auto begin = literal(tree, unary->interval->begin);
                    const auto end = literal(tree, unary->interval->end);
                    if (!begin || !end) return false;
                    if (unary->interval->inclusive && *end == std::numeric_limits<unsigned>::max()) return false;
                    item.range = bit_range{ *begin, *end + unary->interval->inclusive };
                    id = unary->operand;
                }
                auto span = tree[id].span;
                if (const auto* path = std::get_if<qualified_name_expression>(&tree[id].value)) {
                    if (path->member.text(source) != "encoding") return false;
                    item.encoding = true;
                    span = path->qualifier;
                } else if (!std::holds_alternative<name_expression>(tree[id].value)) return false;
                item.value = { std::string(span.text(source)), span };
                layout.fields.push_back(std::move(item));
            }
            return true;
        }
    }

    void inspect_body(hook& member, const syntax_tree& tree, std::string_view source) {
        std::vector<invocation> calls;
        for (const auto node : statements(member.code, tree).statements) {
            const auto* call = direct_call(tree, node);
            if (!call || call->instruction != instruction_kind::none) return;
            auto& entry = calls.emplace_back(invocation{ { std::string(call->name.text(source)), call->name } });
            for (const auto arg : call->arguments) {
                if (!std::holds_alternative<name_expression>(tree[arg].value)) return;
                const auto span = tree[arg].span;
                entry.arguments.push_back({ std::string(span.text(source)), span });
            }
        }
        member.calls = std::move(calls);
    }

    void inspect_body(instruction& ins, syntax_tree& tree, std::string_view source) {
        std::vector<word> words;
        for (const auto node : statements(ins.code, tree).statements) {
            const auto* call = direct_call(tree, node);
            if (!call || call->instruction != instruction_kind::emit || call->arguments.size() != 1) return;
            auto& layout = words.emplace_back(word{ call->word_bits });
            if (!fields(tree, source, call->arguments.front(), layout)) return;
            for (const auto& field : layout.fields) {
                if (std::ranges::none_of(ins.operands, [&](const operand& arg) { return arg.id.text == field.value.text; })) return;
            }
        }
        // In a field layout the shift places bits in the output word. A
        // normal shift inside a computed expression retains its own width.
        for (const auto& word : words) {
            for (const auto& field : word.fields) {
                if (field.placement) std::get<binary_expression>(tree.nodes[field.placement->index].value).field_placement = true;
            }
        }
        ins.words = std::move(words);
    }

    void parse_declaration(parse_result& output, std::string_view source, std::span<const token> tokens) {
        try {
            reader(output, source, tokens).parse();
        } catch (const syntax_diagnostic& diagnostic) {
            output.syntax_diagnostics.push_back(diagnostic);
        }
    }
}
