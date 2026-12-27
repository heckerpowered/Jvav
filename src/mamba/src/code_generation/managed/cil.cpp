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
            } else if (const auto* number = std::get_if<sized_integer>(&value)) {
                if (integer_width(number->type) > 32) {
                    out.u1(0x21);
                    out.u8(number->low_bits());
                } else {
                    out.u1(0x20);
                    out.u4(static_cast<std::uint32_t>(number->low_bits()));
                }
            } else if (const auto* number = std::get_if<float>(&value)) {
                out.u1(0x22); // ldc.r4
                out.u4(std::bit_cast<std::uint32_t>(*number));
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

        void division(code& out, type_symbol type, bool remainder) {
            if (is_unsigned_integer(type)) return out.u1(remainder ? 0x5e : 0x5c);
            const auto width = integer_width(type);
            if (width == 32 || width == 64) {
                // Avoid the CLR overflow at MIN / -1 and MIN % -1.
                // For divisor -1, replace (x, -1) with (neg x, 1).
                out.u1(0x25); // dup
                out.u1(0x15); // ldc.i4.m1
                if (width == 64) out.u1(0x6a);
                out.u1(0x33); out.u1(width == 64 ? 4 : 3); // bne.un.s
                out.u1(0x26); // pop
                out.u1(0x65); // neg
                out.u1(0x17); // ldc.i4.1
                if (width == 64) out.u1(0x6a);
            }
            out.u1(remainder ? 0x5d : 0x5b);
        }

        void explicit_local(code& out, std::uint16_t encoding, const local_access& access, std::size_t arguments) {
            // A callee's arguments become caller locals when expanded.
            const bool argument = access.slot < arguments;
            const auto index = argument ? access.slot : access.slot - arguments;
            const bool store = access.access == slot_access::store;
            if (encoding <= 0x0d && index < 4 && !(argument && store)) {
                return out.u1((argument ? 0x02 : store ? 0x0a : 0x06) + index);
            }
            // Both forms list load, address and store in that order.
            const auto operation = store ? 2 : access.access == slot_access::address ? 1 : 0;
            if (encoding <= UINT8_MAX && index <= UINT8_MAX) {
                out.u1((argument ? 0x0e : 0x11) + operation);
                return out.u1(index);
            }
            extended(out, (argument ? 0x09 : 0x0c) + operation);
            out.u2(index);
        }

        void explicit_code(code& out, const vm_instruction& ins, const method& body, bytes& heap, const metadata_tokens& tokens) {
            if (const auto* access = std::get_if<local_access>(&ins.operand)) return explicit_local(out, ins.encoding, *access, body.parameters.size());
            if (const auto* edge = std::get_if<branch_target>(&ins.operand)) return out.branch(ins.encoding, edge->label, edge);
            if (const auto* value = std::get_if<pool_literal>(&ins.operand)) return literal(out, heap, body.constants.at(value->index));
            out.emit_opcode(ins.encoding);
            if (const auto* table = std::get_if<branch_table>(&ins.operand)) {
                out.u4(table->labels.size());
                const auto origin = out.size() + table->labels.size() * 4;
                for (const auto label : table->labels) out.displacement(label, origin);
            } else if (const auto* value = std::get_if<immediate>(&ins.operand)) {
                if (value->width == 1) out.u1(value->bits);
                else if (value->width == 4) out.u4(static_cast<std::uint32_t>(value->bits));
                else out.u8(value->bits);
            } else if (const auto* type = std::get_if<metadata_type>(&ins.operand)) out.u4(tokens.type(*type));
            else if (const auto* member = std::get_if<member_operand>(&ins.operand)) {
                switch (member->kind) {
                    case member_kind::field: return out.u4(0x04000001 + member->index);
                    case member_kind::method: return out.u4(0x06000001 + member->index);
                    case member_kind::signature: return out.u4(tokens.signature(member->index));
                }
            }
        }

        void encode_instruction(code& out, const method& body, const instruction& ins, bytes& heap, const metadata_tokens& tokens) {
            using enum opcode;
            const auto [op, type, index] = ins;
            const auto arguments = body.parameters.size();
            switch (op) {
                case explicit_instruction: return explicit_code(out, body.explicit_code.at(index), body, heap, tokens);
                case null_reference: return out.u1(0x14);
                case trap: out.u1(0x14); return out.u1(0x7a);
                case new_array:
                case load_element:
                case store_element:
                    out.u1(op == new_array ? 0x8d : op == load_element ? 0xa3 : 0xa4);
                    out.u4(tokens.type(type));
                    return;
                case allocate_bytes: case load_memory: case store_memory: case copy_memory: case element_address: case checked_address:
                case text_boundary: case text_slice: case load_text_unit: throw std::logic_error("unexpected UTF-8 access in CIL");
                case array_length:
                    out.u1(0x8e); // ldlen
                    out.u1(0x69); // conv.i4
                    return;
                case small_integer:
                    out.u1(0x1f); out.u1(index); // ldc.i4.s
                    if (integer_width(type) > 32) out.u1(0x6a);
                    return;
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
                case double_to_bits: return call_member(out, member_ref::double_to_bits);
                case bits_to_double: return call_member(out, member_ref::bits_to_double);
                case call:         out.u1(0x28); out.u4(0x06000001 + index); return;
                case duplicate:    return out.u1(0x25);
                case discard:      return out.u1(0x26);
                case to_float:
                case to_double:
                    if (is_unsigned_integer(type)) out.u1(0x76); // conv.r.un
                    return out.u1(op == to_float ? 0x6b : 0x6c);
                case truncate_i32: return out.u1(0x69);
                case truncate_i64: return out.u1(0x6a);
                case narrow: return out.u1(0x69); // conv.i4
                case widen: return out.u1(is_unsigned_integer(type) ? 0x6e : 0x6a);
                case normalize: {
                    const auto width = integer_width(type);
                    const auto shift = (width > 32 ? 64 : 32) - width;
                    out.u1(0x1f); out.u1(shift); out.u1(0x62); // shl
                    out.u1(0x1f); out.u1(shift);
                    return out.u1(is_unsigned_integer(type) ? 0x64 : 0x63);
                }
                case negate:       return out.u1(0x65);
                case complement:   return out.u1(0x66);
                case logical_not:  return invert(out);
                case add:
                    if (type == string) return call_member(out, member_ref::concat);
                    return out.u1(0x58);
                case subtract: return out.u1(0x59);
                case multiply: return out.u1(0x5a);
                case divide:
                case modulo:      return division(out, type, op == modulo);
                case left_shift:  return out.u1(0x62);
                case right_shift: return out.u1(is_unsigned_integer(type) ? 0x64 : 0x63);
                case bit_and:  return out.u1(0x5f);
                case bit_or:   return out.u1(0x60);
                case bit_xor:  return out.u1(0x61);
                case equal:
                case unequal:
                    if (type == string) return call_member(out, op == equal ? member_ref::equal : member_ref::unequal);
                    extended(out, 0x01);
                    if (op == unequal) invert(out);
                    return;
                case less:    return extended(out, is_unsigned_integer(type) ? 0x05 : 0x04);
                case greater: return extended(out, is_unsigned_integer(type) ? 0x03 : 0x02);
                // Inverting an unordered comparison also excludes NaN.
                case less_equal:    extended(out, is_floating(type) || is_unsigned_integer(type) ? 0x03 : 0x02); return invert(out);
                case greater_equal: extended(out, is_floating(type) || is_unsigned_integer(type) ? 0x05 : 0x04); return invert(out);
                case label:    return out.mark(index);
                case jump:     return out.branch(0x38, index);
                case if_false: return out.branch(0x39, index);
                case if_true:  return out.branch(0x3a, index);
                case ret:      return out.u1(0x2a);
            }
        }
    } // namespace

    bytes encode(const method& body, bytes& user_strings, const metadata_tokens& tokens) {
        code instructions(body.labels);
        for (const auto& ins : body.code) encode_instruction(instructions, body, ins, user_strings, tokens);
        instructions.resolve();
        return { std::move(instructions.bytes) };
    }
} // namespace mamba::managed::cil
