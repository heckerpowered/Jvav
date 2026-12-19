#include <code_generation/managed/binary.h>
#include <code_generation/managed/module.h>

#include <unordered_map>

namespace mamba::managed {
    namespace {
        using bytes = binary<std::endian::big>;
        using code = method_body<std::endian::big, branch_origin::opcode>;
        using enum type_symbol;

        std::string_view descriptor(type_symbol type) {
            if (is_enum_type(type)) type = integer;
            switch (type) {
                case integer:   return "I";
                case boolean:   return "Z";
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
                } else if (const auto* number = std::get_if<double>(&value)) {
                    entry.u1(6);
                    entry.u8(std::bit_cast<std::uint64_t>(*number));
                } else {
                    return reference(8, text(*std::get<constant_string>(value)));
                }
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
                    next += entry.bytes.front() == 6 ? 2 : 1; // Double occupies two pool entries.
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
                count += type == real ? 2 : 1;
            }
        };

        void local(code& out, bool store, type_symbol type, std::size_t slot) {
            const auto load = type == real ? 0x18 : type == string ? 0x19 : 0x15;
            if (slot > UINT8_MAX) out.u1(0xc4); // wide
            out.u1(load + (store ? 0x21 : 0));
            if (slot > UINT8_MAX) out.u2(slot);
            else out.u1(slot);
        }

        void compare(code& out, opcode op, bool floating) {
            // dcmpg orders NaN above both operands for < and <=. dcmpl
            // orders it below for > and >=, so ordered tests always fail.
            if (floating) out.u1(op == opcode::less || op == opcode::less_equal ? 0x98 : 0x97);
            switch (op) {
                case opcode::equal:         out.u1(floating ? 0x99 : 0x9f); break;
                case opcode::unequal:       out.u1(floating ? 0x9a : 0xa0); break;
                case opcode::less:          out.u1(floating ? 0x9b : 0xa1); break;
                case opcode::greater_equal: out.u1(floating ? 0x9c : 0xa2); break;
                case opcode::greater:       out.u1(floating ? 0x9d : 0xa3); break;
                case opcode::less_equal:    out.u1(floating ? 0x9e : 0xa4); break;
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

            void encode(code& out, const instruction& ins, const method& body, const frame& layout) {
                const auto [op, type, index] = ins;
                const bool wide = type == real;
                using enum opcode;
                switch (op) {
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
                    case to_double:    return out.u1(0x87);
                    case negate:       return out.u1(wide ? 0x77 : 0x74);
                    case complement:   out.u1(0x02); return out.u1(0x82);
                    case logical_not:  out.u1(0x04); return out.u1(0x82);
                    case add:
                        if (type == string) return string_operation(out, pool, op);
                        return out.u1(wide ? 0x63 : 0x60);
                    case subtract:     return out.u1(wide ? 0x67 : 0x64);
                    case multiply:     return out.u1(wide ? 0x6b : 0x68);
                    case divide:       return out.u1(wide ? 0x6f : 0x6c);
                    case bit_and:      return out.u1(0x7e);
                    case bit_or:       return out.u1(0x80);
                    case bit_xor:      return out.u1(0x82);
                    case equal:
                    case unequal:
                    case less:
                    case less_equal:
                    case greater:
                    case greater_equal:
                        if (type == string) return string_operation(out, pool, op);
                        return compare(out, op, wide);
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
                        if (type == string) return out.u1(0xb0);
                        return out.u1(wide ? 0xaf : 0xac);
                }
            }

            void write_method(bytes& out, const method& body, std::size_t index) {
                frame layout;
                for (const auto type : body.parameters) layout.allocate(type);
                require_size(layout.count <= 255);
                for (const auto type : body.locals) layout.allocate(type);
                code instructions(body.labels);
                for (const auto& ins : body.code) encode(instructions, ins, body, layout);
                instructions.resolve();
                if (instructions.size() > UINT16_MAX || layout.count > UINT16_MAX || body.max_stack > UINT16_MAX) {
                    throw method_limit(index, body);
                }

                const auto init = body.kind == method_kind::type_initializer;
                out.u2(init ? 0x0008 : body.kind == method_kind::function ? 0x0009 : 0x000a);
                out.u2(pool.text(init ? "<clinit>" : body.name));
                out.u2(pool.text(descriptor(body)));
                out.u2(1); // Code attribute only
                out.u2(pool.text("Code"));
                out.u4(12 + instructions.size());
                out.u2(body.max_stack);
                out.u2(layout.count);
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
