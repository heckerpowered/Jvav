#include <code_generation/managed/cil.h>

namespace mamba::managed::cil {
    void compressed(bytes& out, std::size_t value) {
        require_size(value <= 0x1fffffff);
        if (value <= 0x7f) return out.u1(value);
        if (value > 0x3fff) {
            out.u1(0xc0 | (value >> 24));
            out.u1(value >> 16);
            out.u1(value >> 8);
        } else {
            out.u1(0x80 | (value >> 8));
        }
        out.u1(value);
    }

    namespace {
        using code = method_body<std::endian::little, branch_origin::next_instruction>;
        using enum type_symbol;

        std::size_t add_string(bytes& heap, std::string_view text) {
            const auto offset = heap.size();
            require_size(offset <= 0xffffff);
            const auto units = utf16(text);
            compressed(heap, units.size() * 2 + 1);
            // ECMA-335 II.24.2.4 specifies a trailing byte for special characters.
            bool special = false;
            for (const auto ch : units) {
                heap.u2(ch);
                if (ch >= 0x7f || (ch >= 1 && ch <= 8) || (ch >= 14 && ch <= 31) || ch == 0x27 || ch == 0x2d) special = true;
            }
            heap.u1(special);
            return offset;
        }

        void literal(code& out, bytes& heap, const constant_value& value) {
            if (const auto* number = std::get_if<std::int32_t>(&value)) {
                out.u1(0x20); // ldc.i4
                out.u4(static_cast<std::uint32_t>(*number));
            } else if (const auto* number = std::get_if<double>(&value)) {
                out.u1(0x23); // ldc.r8
                out.u8(std::bit_cast<std::uint64_t>(*number));
            } else if (const auto* flag = std::get_if<bool>(&value)) {
                out.u1(*flag ? 0x17 : 0x16);
            } else {
                out.u1(0x72); // ldstr
                out.u4(0x70000000 | add_string(heap, *std::get<constant_string>(value)));
            }
        }

        void extended(code& out, std::uint8_t operation) {
            out.u1(0xfe);
            out.u1(operation);
        }

        void invert(code& out) {
            out.u1(0x16); // ldc.i4.0
            extended(out, 0x01); // ceq
        }

        void call_member(code& out, member_ref method) {
            out.u1(0x28);
            out.u4(0x0a000000 | static_cast<std::uint32_t>(method));
        }

        void encode_instruction(code& out, const method& body, const instruction& ins, bytes& heap) {
            using enum opcode;
            const auto [op, type, index] = ins;
            const auto arguments = body.parameters.size();
            switch (op) {
                case constant: return literal(out, heap, body.constants.at(index));
                case load:
                case store:
                    if (index < arguments) {
                        extended(out, op == load ? 0x09 : 0x0b); // ldarg / starg
                        out.u2(index);
                    } else {
                        extended(out, op == load ? 0x0c : 0x0e); // ldloc / stloc
                        out.u2(index - arguments);
                    }
                    return;
                case load_static:  out.u1(0x7e); out.u4(0x04000001 + index); return;
                case store_static: out.u1(0x80); out.u4(0x04000001 + index); return;
                case thread_fence: return call_member(out, member_ref::memory_barrier);
                case call:         out.u1(0x28); out.u4(0x06000001 + index); return;
                case duplicate:    return out.u1(0x25);
                case discard:      return out.u1(0x26);
                case to_double:    return out.u1(0x6c);
                case negate:       return out.u1(0x65);
                case complement:   return out.u1(0x66);
                case logical_not:  return invert(out);
                case add:
                    if (type == string) return call_member(out, member_ref::concat);
                    return out.u1(0x58);
                case subtract: return out.u1(0x59);
                case multiply: return out.u1(0x5a);
                case divide:   return out.u1(0x5b);
                case bit_and:  return out.u1(0x5f);
                case bit_or:   return out.u1(0x60);
                case bit_xor:  return out.u1(0x61);
                case equal:
                case unequal:
                    if (type == string) return call_member(out, op == equal ? member_ref::equal : member_ref::unequal);
                    extended(out, 0x01);
                    if (op == unequal) invert(out);
                    return;
                case less:    return extended(out, 0x04);
                case greater: return extended(out, 0x02);
                // Inverting an unordered comparison also excludes NaN.
                case less_equal:    extended(out, type == real ? 0x03 : 0x02); return invert(out);
                case greater_equal: extended(out, type == real ? 0x05 : 0x04); return invert(out);
                case label:    return out.mark(index);
                case jump:     return out.branch(0x38, index);
                case if_false: return out.branch(0x39, index);
                case if_true:  return out.branch(0x3a, index);
                case ret:      return out.u1(0x2a);
            }
        }
    } // namespace

    bytes encode(const method& body, bytes& user_strings) {
        code instructions(body.labels);
        for (const auto& ins : body.code) encode_instruction(instructions, body, ins, user_strings);
        instructions.resolve();
        return { std::move(instructions.bytes) };
    }
} // namespace mamba::managed::cil
