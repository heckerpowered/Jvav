#include <code_generation/managed/binary.h>
#include <code_generation/managed/module.h>

#include <stdexcept>
#include <unordered_map>

namespace mamba::managed {
    namespace {
        using bytes = binary<std::endian::big>;
        using code = method_body<std::endian::big, branch_origin::opcode>;
        using enum type_symbol;

        std::string descriptor(type_symbol type) {
            if (has_array_storage(type)) return "[" + descriptor(element_type(type));
            if (type == integer_type(8)) return "B";
            if (type == integer_type(16)) return "S";
            if (type == char16 || type == integer_type(16, true)) return "C";
            if (is_integer(type)) return integer_width(type) > 32 ? "J" : "I";
            if (is_enum_type(type)) type = integer;
            switch (type) {
                case integer:   return "I";
                case boolean:   return "Z";
                case single:    return "F";
                case real:      return "D";
                case string:    return "Ljava/lang/String;";
                case void_type: return "V";
                default: throw std::logic_error("invalid JVM type");
            }
        }

        std::string descriptor(const method& body) {
            std::string signature = "(";
            for (const auto type : body.parameters) signature += descriptor(type);
            signature += ')';
            signature += descriptor(body.result);
            return signature;
        }

        // CONSTANT_Utf8 stores UTF-16 code units separately, including
        // surrogate pairs. U+0000 uses the two-byte encoding C0 80.
        std::string modified_utf8(std::string_view value) {
            std::string result;
            for (const auto unit : utf16(value)) {
                if (unit && unit < 0x80) {
                    result += static_cast<char>(unit);
                } else {
                    if (unit >= 0x800) {
                        result += static_cast<char>(0xe0 | (unit >> 12));
                        result += static_cast<char>(0x80 | ((unit >> 6) & 63));
                    } else {
                        result += static_cast<char>(0xc0 | (unit >> 6));
                    }
                    result += static_cast<char>(0x80 | (unit & 63));
                }
            }
            return result;
        }

        class constant_pool {
        public:
            std::size_t text(std::string_view value) {
                const auto encoded = modified_utf8(value);
                bytes entry;
                entry.u1(1);
                entry.u2(encoded.size());
                entry.append(encoded);
                return intern(entry);
            }

            std::size_t class_ref(std::string_view name) { return reference(7, text(name)); }

            std::size_t member(bool field, std::size_t owner, std::string_view name, std::string_view signature) {
                const auto pair = reference(12, text(name), text(signature));
                return reference(field ? 9 : 10, owner, pair);
            }

            std::size_t literal(const constant_value& value) {
                bytes entry;
                if (const auto* number = std::get_if<std::int32_t>(&value)) {
                    entry.u1(3);
                    entry.u4(static_cast<std::uint32_t>(*number));
                } else if (const auto* number = std::get_if<sized_integer>(&value)) {
                    if (integer_width(number->type) > 32) {
                        entry.u1(5);
                        entry.u8(number->low_bits());
                    } else {
                        entry.u1(3);
                        entry.u4(static_cast<std::uint32_t>(number->low_bits()));
                    }
                } else if (const auto* number = std::get_if<float>(&value)) {
                    return float_literal(std::bit_cast<std::uint32_t>(*number));
                } else if (const auto* number = std::get_if<double>(&value)) {
                    entry.u1(6);
                    entry.u8(std::bit_cast<std::uint64_t>(*number));
                } else {
                    return reference(8, text(*std::get<constant_string>(value)));
                }
                return intern(entry);
            }

            std::size_t float_literal(std::uint32_t bits) {
                bytes entry;
                entry.u1(4);
                entry.u4(bits);
                return intern(entry);
            }

            void write(bytes& output) const {
                output.u2(next);
                output.append(entries.bytes);
            }

        private:
            std::size_t next = 1;
            bytes entries;
            std::unordered_map<std::string, std::size_t> indices;

            std::size_t reference(std::uint8_t tag, std::size_t first, std::size_t second = 0) {
                bytes entry;
                entry.u1(tag);
                entry.u2(first);
                if (second) entry.u2(second);
                return intern(entry);
            }

            std::size_t intern(const bytes& entry) {
                const auto [it, inserted] = indices.emplace(entry.bytes, next);
                if (inserted) {
                    entries.append(entry.bytes);
                    next += (entry.bytes.front() == 5 || entry.bytes.front() == 6) ? 2 : 1; // Long and double occupy two entries.
                    require_size(next <= UINT16_MAX);
                }
                return it->second;
            }
        };

        struct frame {
            std::vector<std::size_t> slots;
            std::size_t count = 0;

            void allocate(type_symbol type) {
                slots.push_back(count);
                count += type == real || integer_width(type) > 32 ? 2 : 1;
            }
        };

        void local(code& out, bool store, type_symbol type, std::size_t slot) {
            const auto load = type == single ? 0x17 : type == real ? 0x18 : is_reference_type(type) ? 0x19 : integer_width(type) > 32 ? 0x16 : 0x15;
            if (slot > UINT8_MAX) out.u1(0xc4); // wide
            out.u1(load + (store ? 0x21 : 0));
            if (slot > UINT8_MAX) out.u2(slot);
            else out.u1(slot);
        }

        void explicit_local(code& out, std::uint16_t encoding, const local_access& access, const frame& layout) {
            const auto slot = access.temporary ? layout.count + access.slot : layout.slots.at(access.slot);
            auto op = static_cast<std::uint8_t>(encoding);
            // An inlined compact local can move to any physical slot.
            const bool store = access.access == slot_access::store;
            const auto first = store ? 0x3b : 0x1a;
            if (op >= first && op < first + 20) {
                const auto family = (op - first) / 4;
                if (slot < 4) return out.u1(first + 4 * family + slot);
                op = (store ? 0x36 : 0x15) + family;
            }
            const bool wide = encoding > UINT8_MAX || slot > UINT8_MAX;
            if (wide) out.u1(0xc4);
            out.u1(op);
            if (wide) out.u2(slot);
            else out.u1(slot);
            if (op == 0x84) { // iinc
                if (wide) out.u2(static_cast<std::uint16_t>(access.increment));
                else out.u1(static_cast<std::uint8_t>(access.increment));
            }
        }

        void compare(code& out, opcode op, type_symbol type, bool against_zero) {
            // cmpg orders NaN above both operands for < and <=. cmpl orders
            // it below for > and >=, so ordered comparisons always fail.
            if (is_floating(type)) out.u1((type == single ? 0x95 : 0x97) + (op == opcode::less || op == opcode::less_equal));
            switch (op) {
                case opcode::equal:         out.u1(against_zero ? 0x99 : 0x9f); break;
                case opcode::unequal:       out.u1(against_zero ? 0x9a : 0xa0); break;
                case opcode::less:          out.u1(against_zero ? 0x9b : 0xa1); break;
                case opcode::greater_equal: out.u1(against_zero ? 0x9c : 0xa2); break;
                case opcode::greater:       out.u1(against_zero ? 0x9d : 0xa3); break;
                case opcode::less_equal:    out.u1(against_zero ? 0x9e : 0xa4); break;
                default: throw std::logic_error("invalid JVM comparison");
            }
            out.u2(7);                         // if true, jump to iconst_1
            out.u1(0x03);                      // iconst_0
            out.u1(0xa7); out.u2(4);           // goto join
            out.u1(0x04);                      // iconst_1
        }

        void string_operation(code& out, constant_pool& pool, opcode op) {
            const auto owner = pool.class_ref("java/lang/String");
            out.u1(0xb6); // invokevirtual
            if (op == opcode::add) {
                out.u2(pool.member(false, owner, "concat", "(Ljava/lang/String;)Ljava/lang/String;"));
            } else {
                out.u2(pool.member(false, owner, "equals", "(Ljava/lang/Object;)Z"));
                if (op == opcode::unequal) {
                    out.u1(0x04);
                    out.u1(0x82); // ixor
                }
            }
        }

        struct class_writer {
            constant_pool pool;
            std::vector<std::size_t> fields;
            std::vector<std::size_t> methods;

            void explicit_code(code& out, const vm_instruction& ins, const method& body, const frame& layout) {
                const auto op = ins.encoding;
                if (const auto* access = std::get_if<local_access>(&ins.operand)) return explicit_local(out, op, *access, layout);
                if (const auto* edge = std::get_if<branch_target>(&ins.operand)) return out.branch(op, edge->label, edge);
                if (const auto* table = std::get_if<branch_table>(&ins.operand)) {
                    const auto origin = out.size();
                    out.u1(op);
                    out.align(4);
                    out.displacement(table->labels.front(), origin);
                    if (op == 0xaa) { // tableswitch
                        for (const auto bound : table->keys) out.u4(static_cast<std::uint32_t>(bound));
                    } else out.u4(table->keys.size());
                    for (std::size_t i = 1; i < table->labels.size(); ++i) {
                        if (op == 0xab) out.u4(static_cast<std::uint32_t>(table->keys[i - 1]));
                        out.displacement(table->labels[i], origin);
                    }
                    return;
                }
                if (op == 0x12 || op == 0x13 || op == 0x14) {
                    std::size_t entry;
                    if (const auto* literal = std::get_if<pool_literal>(&ins.operand)) entry = pool.literal(body.constants.at(literal->index));
                    else if (const auto* type = std::get_if<metadata_type>(&ins.operand)) entry = pool.class_ref(type->type == string ? "java/lang/String" : descriptor(type->type));
                    else entry = pool.float_literal(std::get<immediate>(ins.operand).bits);
                    if (op == 0x12 && entry <= UINT8_MAX) {
                        out.u1(op);
                        return out.u1(entry);
                    }
                    out.u1(op == 0x12 ? 0x13 : op); // Widen ldc if another method filled the pool.
                    return out.u2(entry);
                }
                out.emit_opcode(op);
                if (const auto* value = std::get_if<immediate>(&ins.operand)) {
                    if (value->width == 1) out.u1(value->bits);
                    else out.u2(static_cast<std::uint16_t>(value->bits));
                } else if (const auto* type = std::get_if<metadata_type>(&ins.operand)) {
                    out.u2(pool.class_ref(type->type == string ? "java/lang/String" : descriptor(type->type)));
                } else if (const auto* shape = std::get_if<array_shape>(&ins.operand)) {
                    out.u2(pool.class_ref(descriptor(shape->type)));
                    out.u1(shape->dimensions);
                }
            }

            void array_operation(code& out, opcode op, type_symbol element) {
                // The component descriptor selects both the newarray atype
                // and the matching xaload/xastore pair.
                const auto component = descriptor(element);
                if (is_reference_type(element)) {
                    if (op == opcode::new_array) {
                        out.u1(0xbd);
                        out.u2(pool.class_ref(element == string ? "java/lang/String" : component));
                    } else out.u1(op == opcode::load_element ? 0x32 : 0x53);
                    return;
                }
                struct encoding { char descriptor; unsigned atype, load; };
                static constexpr encoding primitives[] = {
                    { 'Z', 4, 0x33 }, { 'C', 5, 0x34 }, { 'F', 6, 0x30 }, { 'D', 7, 0x31 },
                    { 'B', 8, 0x33 }, { 'S', 9, 0x35 }, { 'I', 10, 0x2e }, { 'J', 11, 0x2f }
                };
                for (const auto& entry : primitives) {
                    if (entry.descriptor != component.front()) continue;
                    if (op == opcode::new_array) {
                        out.u1(0xbc);
                        out.u1(entry.atype);
                    } else out.u1(entry.load + (op == opcode::store_element ? 0x21 : 0));
                    return;
                }
                throw std::logic_error("invalid JVM array element");
            }

            void encode(code& out, const instruction& ins, const method& body, const frame& layout) {
                const auto [op, type, index] = ins;
                const auto bits = integer_width(type);
                const bool long_value = bits > 32;
                const bool wide = type == real || long_value;
                const auto arithmetic = type == real ? 3 : type == single ? 2 : long_value ? 1 : 0;
                auto unsigned_operation = [&](std::string_view name, std::string_view signature) {
                    const auto owner = pool.class_ref(long_value ? "java/lang/Long" : "java/lang/Integer");
                    out.u1(0xb8);
                    out.u2(pool.member(false, owner, name, signature));
                };
                using enum opcode;
                switch (op) {
                    case explicit_instruction: return explicit_code(out, body.explicit_code.at(index), body, layout);
                    case null_reference: return out.u1(0x01);
                    case trap: out.u1(0x01); return out.u1(0xbf);
                    case new_array:
                    case load_element:
                    case store_element: return array_operation(out, op, type);
                    case allocate_bytes: case load_memory: case store_memory: case copy_memory: case element_address: case checked_address:
                    case text_boundary: case text_slice: case load_text_unit: throw std::logic_error("unexpected UTF-8 access in JVM bytecode");
                    case array_length: return out.u1(0xbe);
                    case small_integer:
                        out.u1(0x10); out.u1(index); // bipush
                        if (long_value) out.u1(0x85);
                        return;
                    case constant:
                        if (type == boolean) {
                            out.u1(std::get<bool>(body.constants[index]) ? 0x04 : 0x03);
                        } else {
                            out.u1(wide ? 0x14 : 0x13); // ldc2_w / ldc_w
                            out.u2(pool.literal(body.constants[index]));
                        }
                        return;
                    case load:
                    case store: return local(out, op == store, type, layout.slots.at(index));
                    case load_static:  out.u1(0xb2); out.u2(fields.at(index)); return;
                    case store_static: out.u1(0xb3); out.u2(fields.at(index)); return;
                    case call:         out.u1(0xb8); out.u2(methods.at(index)); return;
                    case double_to_bits:
                    case bits_to_double: {
                        const auto owner = pool.class_ref("java/lang/Double");
                        out.u1(0xb8);
                        out.u2(op == double_to_bits ? pool.member(false, owner, "doubleToRawLongBits", "(D)J") :
                                                    pool.member(false, owner, "longBitsToDouble", "(J)D"));
                        return;
                    }
                    case thread_fence: {
                        const auto order = static_cast<fence_order>(index);
                        const auto name = order == fence_order::acquire ? "acquireFence" :
                                          order == fence_order::release ? "releaseFence" : "fullFence";
                        const auto owner = pool.class_ref("java/lang/invoke/VarHandle");
                        out.u1(0xb8); // invokestatic
                        out.u2(pool.member(false, owner, name, "()V"));
                        return;
                    }
                    case duplicate:    return out.u1(wide ? 0x5c : 0x59);
                    case discard:      return out.u1(wide ? 0x58 : 0x57);
                    case to_float:
                    case to_double:
                        if (type == single) return out.u1(0x8d); // f2d
                        if (type == real) return out.u1(0x90); // d2f
                        if (bits == 32 && is_unsigned_integer(type)) unsigned_operation("toUnsignedLong", "(I)J");
                        if (long_value || (bits == 32 && is_unsigned_integer(type))) return out.u1(op == to_float ? 0x89 : 0x8a);
                        return out.u1(op == to_float ? 0x86 : 0x87);
                    case truncate_i32: return out.u1(type == single ? 0x8b : 0x8e);
                    case truncate_i64: return out.u1(type == single ? 0x8c : 0x8f);
                    case narrow: return out.u1(0x88); // l2i
                    case widen:
                        if (bits == 32 && is_unsigned_integer(type)) return unsigned_operation("toUnsignedLong", "(I)J");
                        return out.u1(0x85);
                    case normalize: {
                        const auto shift = (long_value ? 64 : 32) - bits;
                        out.u1(0x10); out.u1(shift); out.u1(0x78 + long_value);
                        out.u1(0x10); out.u1(shift);
                        return out.u1((is_unsigned_integer(type) ? 0x7c : 0x7a) + long_value);
                    }
                    case negate: return out.u1(0x74 + arithmetic);
                    case complement:
                        out.u1(0x02);
                        if (long_value) out.u1(0x85);
                        return out.u1(0x82 + long_value);
                    case logical_not:  out.u1(0x04); return out.u1(0x82);
                    case add:
                        if (type == string) return string_operation(out, pool, op);
                        return out.u1(0x60 + arithmetic);
                    case subtract:     return out.u1(0x64 + arithmetic);
                    case multiply:     return out.u1(0x68 + arithmetic);
                    case divide:
                        if (is_unsigned_integer(type)) return unsigned_operation("divideUnsigned", long_value ? "(JJ)J" : "(II)I");
                        return out.u1(0x6c + arithmetic);
                    case modulo:
                        if (is_unsigned_integer(type)) return unsigned_operation("remainderUnsigned", long_value ? "(JJ)J" : "(II)I");
                        return out.u1(0x70 + arithmetic);
                    case left_shift:   return out.u1(0x78 + long_value);
                    case right_shift:  return out.u1((is_unsigned_integer(type) ? 0x7c : 0x7a) + long_value);
                    case bit_and:      return out.u1(0x7e + long_value);
                    case bit_or:       return out.u1(0x80 + long_value);
                    case bit_xor:      return out.u1(0x82 + long_value);
                    case equal:
                    case unequal:
                    case less:
                    case less_equal:
                    case greater:
                    case greater_equal:
                        if (type == string) return string_operation(out, pool, op);
                        if (is_unsigned_integer(type)) {
                            unsigned_operation("compareUnsigned", long_value ? "(JJ)I" : "(II)I");
                        } else if (long_value) {
                            out.u1(0x94); // lcmp
                        }
                        return compare(out, op, type, is_floating(type) || long_value || is_unsigned_integer(type));
                    case label: return out.mark(index);
                    case if_true:
                    case if_false:
                        // Invert the short condition to skip a full-width goto_w.
                        out.u1(op == if_true ? 0x99 : 0x9a);
                        out.u2(8);
                        [[fallthrough]];
                    case jump: return out.branch(0xc8, index);
                    case ret:
                        if (type == void_type) return out.u1(0xb1);
                        if (is_reference_type(type)) return out.u1(0xb0);
                        return out.u1(0xac + arithmetic);
                }
            }

            void write_method(bytes& out, const method& body, std::size_t index) {
                frame layout;
                for (const auto type : body.parameters) layout.allocate(type);
                require_size(layout.count <= 255);
                for (const auto type : body.locals) layout.allocate(type);
                const auto max_locals = layout.count + body.temporary_words;
                if (max_locals > UINT16_MAX || body.max_stack > UINT16_MAX) throw method_limit(index, body);
                code instructions(body.labels);
                for (const auto& ins : body.code) encode(instructions, ins, body, layout);
                instructions.resolve();
                if (instructions.size() > UINT16_MAX) throw method_limit(index, body);

                const auto init = body.kind == method_kind::type_initializer;
                out.u2(init ? 0x0008 : body.kind == method_kind::function && !body.file_private ? 0x0009 : 0x000a);
                out.u2(pool.text(init ? "<clinit>" : body.name));
                out.u2(pool.text(descriptor(body)));
                out.u2(1); // Code attribute only
                out.u2(pool.text("Code"));
                out.u4(12 + instructions.size());
                out.u2(body.max_stack);
                out.u2(max_locals);
                out.u4(instructions.size());
                out.append(instructions.bytes);
                out.u2(0); // exception table
                out.u2(0); // nested attributes
            }

            std::string write(const module& program) {
                const auto owner = pool.class_ref(program.name);
                bytes members;
                members.u2(0x0031); // public final super
                members.u2(owner);
                members.u2(pool.class_ref("java/lang/Object"));
                members.u2(0);
                members.u2(program.fields.size());
                for (const auto type : program.fields) {
                    const auto name = "$field" + std::to_string(fields.size());
                    fields.push_back(pool.member(true, owner, name, descriptor(type)));
                    members.u2(0x000a); // private static
                    members.u2(pool.text(name));
                    members.u2(pool.text(descriptor(type)));
                    members.u2(0);
                }
                members.u2(program.methods.size());
                for (const auto& body : program.methods) {
                    if (body.kind != method_kind::type_initializer) methods.push_back(pool.member(false, owner, body.name, descriptor(body)));
                }
                for (std::size_t i = 0; i < program.methods.size(); ++i) write_method(members, program.methods[i], i);
                members.u2(0);

                bytes file;
                file.u4(0xcafebabe);
                file.u2(0);
                file.u2(49); // JVMS 4.10.2: verification by type inference, no StackMapTable.
                pool.write(file);
                file.append(members.bytes);
                return std::move(file.bytes);
            }
        };
    } // namespace

    std::string class_file(const module& program) {
        return class_writer{}.write(program);
    }
} // namespace mamba::managed
