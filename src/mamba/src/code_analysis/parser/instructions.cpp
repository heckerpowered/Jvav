#include <code_analysis/parser/instructions.h>
#include <messages.h>

#include <set>

namespace mamba::detail {
    namespace {
        bool word(token_kind kind) {
            using enum token_kind;
            return kind == identifier || kind == number || kind == floating_number || kind == wide_number || kind >= if_keyword;
        }

        bool operand_token(token_kind kind, bool native) {
            using enum token_kind;
            if (word(kind) || kind == minus || kind == plus || kind == dot) return true;
            if (!native) return kind == string_literal || kind == character_literal;
            return kind == star || kind == slash || kind == bang || kind == colon || kind == shift_left ||
                   kind == shift_right || kind == pipe || kind == ampersand || kind == hat || kind == tilde;
        }
    } // namespace

    bool direct_instruction(const assembly_opcode& op, std::span<const token> tokens, std::string_view source, std::span<const std::string_view> locals) {
        if (tokens.empty()) return true;
        // Managed instructions can address locals by name. A zero-operand
        // mnemonic such as MSIL add does not hide add(left, right).
        if (!native_instructions(op.target)) return op.operands != "-";

        std::size_t index = 0;
        bool uses_local = false;
        bool uses_register = false;
        bool start = true;
        unsigned depth = 0;
        for (const auto& part : tokens) {
            using enum token_kind;
            if (start && part.kind == identifier && !branch_operand(op, index)) {
                const auto name = part.text(source);
                const bool local = std::ranges::contains(locals, name);
                const bool reg = find_register(op.target, name);
                if (local && reg) return false;
                uses_local |= local;
                uses_register |= reg;
            }
            if (part.kind == open_bracket || part.kind == open_brace || part.kind == open_parenthesis) ++depth;
            if (depth && (part.kind == close_bracket || part.kind == close_brace || part.kind == close_parenthesis)) --depth;
            start = !depth && part.kind == comma;
            if (start) ++index;
        }
        // A physical register disambiguates target words like the condition
        // eq in csel(w0, w0, w1, eq). A local named w0 still shadows w0.
        return uses_register || !uses_local;
    }

    bool instruction_operands(instruction_set target, std::span<const token> tokens, std::string_view source, std::vector<std::string>& operands) {
        using enum token_kind;
        if (tokens.empty()) return true;
        const auto native = native_instructions(target);
        std::vector<token_kind> delimiters;
        std::string operand;
        const token* previous = nullptr;
        for (const auto& part : tokens) {
            if (part.kind == comma && delimiters.empty()) {
                if (operand.empty()) return false;
                operands.push_back(std::move(operand));
                operand.clear();
                previous = nullptr;
                continue;
            }
            switch (part.kind) {
                case open_parenthesis: delimiters.push_back(close_parenthesis); break;
                case open_brace: delimiters.push_back(close_brace); break;
                case open_bracket: delimiters.push_back(close_bracket); break;
                case close_parenthesis: case close_brace: case close_bracket:
                    if (delimiters.empty() || delimiters.back() != part.kind) return false;
                    delimiters.pop_back();
                    break;
                case comma: break;
                default:
                    if (!operand_token(part.kind, native)) return false;
            }
            // Rebuild from lexer tokens. Source gaps may contain comments or
            // line breaks and must never introduce another assembly statement.
            const auto spelling = part.text(source);
            if (previous && word(previous->kind) && word(part.kind) && previous->offset + previous->length < part.offset)
                operand += ' ';
            if (native && !operand.empty() && operand.back() == '/' && (part.kind == slash || part.kind == star)) return false;
            // Assemblers disagree on 08, 010 and 0b1000. Preserve Jvav's
            // literal value even inside an address or a shift modifier.
            if (native && part.kind == number && spelling.size() > 1 && spelling.front() == '0')
                operand += std::to_string(part.integer_value);
            else operand += spelling;
            previous = &part;
        }
        if (operand.empty() || !delimiters.empty()) return false;
        operands.push_back(std::move(operand));
        return true;
    }

    bool ends_sequence(instruction_set target, std::string_view mnemonic) {
        if (target == instruction_set::jvm) return mnemonic.ends_with("return") || mnemonic == "athrow" ||
            mnemonic == "goto" || mnemonic == "goto_w" || mnemonic == "tableswitch" || mnemonic == "lookupswitch";
        if (target == instruction_set::msil) return mnemonic == "ret" || mnemonic == "throw" || mnemonic == "rethrow" ||
            mnemonic == "br" || mnemonic == "br.s" || mnemonic == "leave" || mnemonic == "leave.s" || mnemonic == "jmp";
        if (target == instruction_set::aarch64) return mnemonic.starts_with("ret") || mnemonic.starts_with("eret") ||
            mnemonic == "b" || mnemonic == "br" || mnemonic.starts_with("braa") || mnemonic.starts_with("brab");
        return mnemonic.starts_with("ret") || mnemonic.starts_with("iret") || mnemonic.starts_with("eret") ||
               mnemonic.starts_with("sysret") || mnemonic.starts_with("sysexit") || mnemonic == "rsm" ||
               mnemonic == "jmp" || mnemonic == "jmpabs";
    }

    void check_instruction_labels(const assembly_expression& code, parse_result& output) {
        // Labels are local to one uninterrupted run of statements. Collect
        // definitions first so both the editor and compiler accept forward jumps.
        auto invalid = [&](const assembly_instruction& op) {
            output.syntax_diagnostics.push_back({ op.span, output.language(msg::instruction_label) });
        };
        std::set<std::string_view> labels;
        for (const auto& op : code.instructions) {
            if (op.mnemonic != "label" || op.operands.size() != 1) continue;
            const auto& name = op.operands.front();
            if (name.starts_with("__") || find_register(code.target, name) || !labels.emplace(name).second) invalid(op);
        }
        for (const auto& op : code.instructions) {
            const auto* description = find_opcode(code.target, op.mnemonic);
            if (!description) continue;
            for (std::size_t i = 0; i < op.operands.size(); ++i) {
                if (!branch_operand(*description, i)) continue;
                const auto& name = op.operands[i];
                if (!names_local_label(code.target, name) || labels.contains(name)) continue;
                invalid(op);
                break;
            }
        }
    }
} // namespace mamba::detail
