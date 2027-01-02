#include <code_generation/managed/binary.h>

#include <algorithm>
#include <charconv>
#include <map>
#include <optional>
#include <set>

namespace mamba::managed {
    namespace {
        using value = std::uint8_t;
        constexpr value i32 = 0x7f, i64 = 0x7e, f32 = 0x7d, f64 = 0x7c, empty = 0x40;

        value representation(type_symbol type) {
            if (type == type_symbol::void_type) return empty;
            if (type == type_symbol::single) return f32;
            if (type == type_symbol::real) return f64;
            if (is_integer(type) && integer_width(type) > 32 && integer_width(type) <= 64) return i64;
            return i32;
        }

        // Section sizes, indices and vector lengths use unsigned LEB128.
        // Integer literals, including bit patterns with the high bit set,
        // require the signed form of the corresponding width.
        struct buffer : binary<std::endian::little> {
            void u(std::size_t number) {
                require_size(number <= UINT32_MAX);
                while (number >= 128) {
                    u1(0x80 | (number & 127));
                    number >>= 7;
                }
                u1(number);
            }

            void literal(std::int64_t number, value type = i32) {
                u1(type == i64 ? 0x42 : 0x41);
                if (type == i32) number = static_cast<std::int32_t>(number);
                while (number < -64 || number >= 64) {
                    u1(0x80 | (number & 127));
                    number >>= 7;
                }
                u1(number & 127);
            }

            void blob(std::string_view data) { u(data.size()); append(data); }
            void section(value id, const buffer& body) { u1(id); blob(body.bytes); }
            void op(value instruction, std::size_t argument) { u1(instruction); u(argument); }
            void get(std::size_t slot) { op(0x20, slot); }
            void set(std::size_t slot) { op(0x21, slot); }
            void tee(std::size_t slot) { op(0x22, slot); }
            void call(std::size_t index) { op(0x10, index); }
            void mem(value instruction, unsigned alignment, unsigned offset = 0) { op(instruction, alignment); u(offset); }
            void trap_if() { op(0x04, empty); u1(0x00); u1(0x0b); }
        };

        struct signature {
            std::vector<value> inputs;
            value result;
        };

        struct function {
            signature type;
            std::vector<value> locals;
            buffer code;

            void write(buffer& out) const {
                buffer payload;
                std::size_t groups = 0;
                for (std::size_t i = 0; i < locals.size(); ++i)
                    if (!i || locals[i] != locals[i - 1]) ++groups;
                payload.u(groups);
                for (std::size_t i = 0; i < locals.size();) {
                    const auto begin = i++;
                    while (i < locals.size() && locals[i] == locals[begin]) ++i;
                    payload.u(i - begin);
                    payload.u1(locals[begin]);
                }
                payload.append(code.bytes);
                payload.u1(0x0b);
                out.blob(payload.bytes);
            }
        };

        signature prototype(const method& body) {
            signature result{ {}, representation(body.result) };
            for (const auto type : body.parameters) result.inputs.push_back(representation(type));
            return result;
        }

        // Scalar FP opcodes have no immediates. Check the stack effect before
        // eliding a host import, even for declarations from the bundled library.
        std::optional<value> scalar_instruction(const method& body) {
            const auto code = body.wasm_instruction;
            if (body.kind != method_kind::host_import || code.size() != 2) return {};
            value opcode{};
            const auto end = code.data() + code.size();
            const auto parsed = std::from_chars(code.data(), end, opcode, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
            const auto type = opcode < 0x99 ? type_symbol::single : type_symbol::real;
            const auto first = type == type_symbol::single ? 0x8b : 0x99;
            if (opcode < first || opcode >= first + 14 || body.result != type) return {};
            if (body.parameters.size() != (opcode < first + 7 ? 1u : 2u)) return {};
            if (!std::ranges::all_of(body.parameters, [type](auto param) { return param == type; })) return {};
            return opcode;
        }

        constexpr std::size_t first_address = 8;
        constexpr std::size_t page = 65536;
        constexpr std::size_t max_pages = 32767;

        // Objects have a length in elements, four bytes of padding and an
        // aligned payload. Strings contain UTF-8 bytes. Each instance owns its
        // arena; references remain stable across memory.grow.
        struct runtime {
            std::size_t first_function;
            std::size_t heap;
            std::vector<function> helpers;
            std::map<std::pair<std::string_view, unsigned>, std::size_t> strings;
            buffer data;
            std::optional<std::size_t> allocation, indexing, concatenation, equality, boundary, slice;
            bool uses_memory = false;

            std::size_t intern(std::string_view text, unsigned stride) {
                uses_memory = true;
                const auto [it, inserted] = strings.try_emplace(std::pair{ text, stride }, first_address + data.size());
                if (inserted) {
                    data.u4(text.size() / stride);
                    data.u4(0);
                    data.append(text);
                    data.align(8);
                    require_size(first_address + data.size() <= max_pages * page);
                }
                return it->second;
            }

            std::size_t add(std::optional<std::size_t>& index, function body) {
                uses_memory = true;
                index = first_function + helpers.size();
                helpers.push_back(std::move(body));
                return *index;
            }

            std::size_t allocate() {
                if (allocation) return *allocation;
                // (length, stride) -> address. Do size arithmetic in i64 so
                // negative lengths and wrapping products trap before a store.
                function body{ { { i32, i32 }, i32 }, { i32, i64, i32 } };
                auto& out = body.code;
                out.op(0x23, heap); out.tee(2); out.u1(0xad);
                out.get(0); out.u1(0xad); out.get(1); out.u1(0xad); out.u1(0x7e); out.u1(0x7c);
                out.literal(15, i64); out.u1(0x7c); out.literal(-8, i64); out.u1(0x83);
                out.tee(3); out.literal(max_pages * page, i64); out.u1(0x56); out.trap_if();
                out.get(3); out.u1(0xa7); out.literal(page - 1); out.u1(0x6a);
                out.literal(16); out.u1(0x76); out.op(0x3f, 0); out.u1(0x6b);
                out.tee(4); out.literal(0); out.u1(0x4a); out.op(0x04, empty);
                out.get(4); out.op(0x40, 0); out.literal(-1); out.u1(0x46); out.trap_if();
                out.u1(0x0b);
                out.get(3); out.u1(0xa7); out.op(0x24, heap);
                out.get(2); out.get(0); out.mem(0x36, 2);
                out.get(2);
                return add(allocation, std::move(body));
            }

            std::size_t address() {
                if (indexing) return *indexing;
                // (object, index, stride) -> payload address. Unsigned
                // comparison rejects both negative and past-the-end indices.
                function body{ { { i32, i32, i32 }, i32 } };
                auto& out = body.code;
                out.get(1); out.get(0); out.mem(0x28, 2); out.u1(0x4f); out.trap_if();
                out.get(0); out.literal(8); out.u1(0x6a);
                out.get(1); out.get(2); out.u1(0x6c); out.u1(0x6a);
                return add(indexing, std::move(body));
            }

            std::size_t text_boundary() {
                if (boundary) return *boundary;
                // Check the full usize before narrowing. End is a boundary
                // even for an empty string, and has no readable code unit.
                function body{ { { i32, i64 }, i32 }, { i64 } };
                auto& out = body.code;
                out.get(1); out.get(0); out.mem(0x28, 2); out.u1(0xad); out.tee(2);
                out.u1(0x5a); out.op(0x04, empty);
                out.get(1); out.get(2); out.u1(0x51); out.u1(0x0f); out.u1(0x0b);
                out.get(0); out.get(1); out.u1(0xa7); out.u1(0x6a); out.mem(0x2d, 0, 8);
                out.literal(0xc0); out.u1(0x71); out.literal(0x80); out.u1(0x47);
                return add(boundary, std::move(body));
            }

            std::size_t text_slice() {
                if (slice) return *slice;
                // Views use the same immutable UTF-8 representation as a
                // string. Materialize a subrange in the instance arena.
                function body{ { { i32, i64, i64 }, i32 }, { i32, i32 } };
                auto& out = body.code;
                out.get(1); out.get(2); out.u1(0x56); out.trap_if();
                for (int i = 1; i <= 2; ++i) {
                    out.get(0); out.get(i); out.call(text_boundary()); out.u1(0x45); out.trap_if();
                }
                out.get(2); out.get(1); out.u1(0x7d); out.u1(0xa7); out.tee(3);
                out.literal(1); out.call(allocate()); out.tee(4); out.literal(8); out.u1(0x6a);
                out.get(0); out.literal(8); out.u1(0x6a); out.get(1); out.u1(0xa7); out.u1(0x6a);
                out.get(3); out.op(0xfc, 10); out.u(0); out.u(0);
                out.get(4);
                return add(slice, std::move(body));
            }

            std::size_t concat() {
                if (concatenation) return *concatenation;
                function body{ { { i32, i32 }, i32 }, { i32, i32, i32 } };
                auto& out = body.code;
                out.get(0); out.mem(0x28, 2); out.tee(2);
                out.get(1); out.mem(0x28, 2); out.tee(3); out.u1(0x6a);
                out.literal(1); out.call(allocate()); out.set(4);
                for (int part = 0; part < 2; ++part) {
                    out.get(4); out.literal(8); out.u1(0x6a);
                    if (part) { out.get(2); out.u1(0x6a); }
                    out.get(part); out.literal(8); out.u1(0x6a);
                    out.get(2 + part);
                    out.op(0xfc, 10); out.u(0); out.u(0); // memory.copy
                }
                out.get(4);
                return add(concatenation, std::move(body));
            }

            std::size_t equal_text() {
                if (equality) return *equality;
                function body{ { { i32, i32 }, i32 }, { i32 } };
                auto& out = body.code;
                out.get(0); out.mem(0x28, 2); out.tee(2);
                out.get(1); out.mem(0x28, 2); out.u1(0x47); out.op(0x04, empty);
                out.literal(0); out.u1(0x0f); out.u1(0x0b);
                out.op(0x02, empty); out.op(0x03, empty);
                out.get(2); out.u1(0x45); out.op(0x0d, 1);
                out.get(2); out.literal(1); out.u1(0x6b); out.set(2);
                for (int part = 0; part < 2; ++part) {
                    out.get(part); out.get(2); out.u1(0x6a); out.mem(0x2d, 0, 8);
                }
                out.u1(0x46); out.op(0x0d, 0);
                out.literal(0); out.u1(0x0f);
                out.u1(0x0b); out.u1(0x0b);
                out.literal(1);
                return add(equality, std::move(body));
            }
        };

        // A method's labels form a general control-flow graph. Each block
        // runs on the Wasm operand stack. Only values live across an edge
        // need shared, typed spill slots (e.g. the left side of && and ?:).
        class emitter {
            struct block {
                std::size_t position;
                std::vector<value> inputs;
                buffer code;
                bool branches = false;
            };

            const module& program;
            const method& body;
            const std::vector<std::size_t>& indices;
            runtime& host;
            function result;
            std::vector<block> blocks;
            std::map<std::size_t, std::size_t> entries;
            std::vector<std::size_t> labels;
            std::set<std::size_t> targets;
            std::vector<value> stack;
            std::map<std::pair<std::size_t, value>, std::size_t> slots;
            buffer out;

            std::size_t temporary(value type, std::size_t depth = SIZE_MAX) {
                auto [it, inserted] = slots.try_emplace({ depth, type }, body.parameters.size() + result.locals.size());
                if (inserted) result.locals.push_back(type);
                return it->second;
            }

            std::size_t entry(std::size_t position) {
                const auto [it, inserted] = entries.try_emplace(position, blocks.size());
                if (inserted) blocks.push_back({ position, stack });
                else if (blocks[it->second].inputs != stack) throw std::logic_error("inconsistent WebAssembly stack at join");
                return it->second;
            }

            value pop() {
                if (stack.empty()) throw std::logic_error("missing WebAssembly operand");
                const auto type = stack.back();
                stack.pop_back();
                return type;
            }

            void push(value type) {
                if (type != empty) stack.push_back(type);
            }

            void spill() {
                for (auto i = stack.size(); i; --i) out.set(temporary(stack[i - 1], i - 1));
            }

            void constant(const constant_value& item, type_symbol source) {
                const auto type = representation(source);
                if (const auto* number = std::get_if<std::int32_t>(&item)) out.literal(*number, type);
                else if (const auto* number = std::get_if<sized_integer>(&item)) out.literal(number->low_bits(), type);
                else if (const auto* flag = std::get_if<bool>(&item)) out.literal(*flag);
                else if (const auto* number = std::get_if<float>(&item)) {
                    out.u1(0x43);
                    out.u4(std::bit_cast<std::uint32_t>(*number));
                } else if (const auto* number = std::get_if<double>(&item)) {
                    out.u1(0x44);
                    out.u8(std::bit_cast<std::uint64_t>(*number));
                } else out.literal(host.intern(*std::get<constant_string>(item), stride(text_unit(source))));
            }

            void comparison(opcode op, type_symbol type) {
                using enum opcode;
                const auto repr = representation(type);
                if (is_text(type)) {
                    out.call(host.equal_text());
                    if (op == unequal) out.u1(0x45);
                    return;
                }
                const bool floating = is_floating(type);
                const int base = repr == i32 ? 0x46 : repr == i64 ? 0x51 : repr == f32 ? 0x5b : 0x61;
                if (op == equal || op == unequal) return out.u1(base + (op == unequal));
                const int order = op == less ? 0 : op == greater ? 1 : op == less_equal ? 2 : 3;
                out.u1(base + 2 + (floating ? order : order * 2 + is_unsigned_integer(type)));
            }

            void arithmetic(opcode op, type_symbol type) {
                using enum opcode;
                if (is_text(type)) return out.call(host.concat());
                const auto repr = representation(type);
                const bool wide = repr == i64;
                const bool positive = is_unsigned_integer(type);
                const int base = repr == i32 ? 0x6a : wide ? 0x7c : repr == f32 ? 0x92 : 0xa0;
                switch (op) {
                    case add: return out.u1(base);
                    case subtract: return out.u1(base + 1);
                    case multiply: return out.u1(base + 2);
                    case divide: {
                        if (is_floating(type) || positive) return out.u1(base + 3 + positive);
                        // Wasm traps on signed MIN / -1. Jvav wraps, as for
                        // unary negation. Leave division by zero as a trap.
                        const auto rhs = temporary(repr);
                        const auto lhs = temporary(repr, SIZE_MAX - 1);
                        out.set(rhs); out.set(lhs);
                        out.get(rhs); out.literal(-1, repr); out.u1(wide ? 0x51 : 0x46);
                        out.op(0x04, repr);
                        out.literal(0, repr); out.get(lhs); out.u1(base + 1);
                        out.u1(0x05);
                        out.get(lhs); out.get(rhs); out.u1(base + 3);
                        return out.u1(0x0b);
                    }
                    case modulo: return out.u1(base + 5 + positive);
                    case bit_and: return out.u1(base + 7);
                    case bit_or: return out.u1(base + 8);
                    case bit_xor: return out.u1(base + 9);
                    case left_shift:
                    case right_shift:
                        if (wide) out.u1(0xad); // The shared IR uses i32 shift counts.
                        return out.u1(base + (op == left_shift ? 10 : 11 + positive));
                    default: throw std::logic_error("invalid WebAssembly arithmetic");
                }
            }

            static unsigned stride(type_symbol type) {
                if (type == type_symbol::boolean) return 1;
                if (integer_width(type)) return mamba::stride(type);
                return representation(type) == i64 || representation(type) == f64 ? 8 : 4;
            }

            void check_address() {
                const auto type = pop();
                const auto saved = temporary(type, SIZE_MAX - 1);
                out.tee(saved);
                if (type == i64) {
                    out.literal(UINT32_MAX, i64);
                    out.u1(0x56);
                } else out.u1(0x45);
                out.trap_if();
                out.get(saved);
                if (type == i64) out.u1(0xa7);
                push(i32);
            }

            // Loads may be unaligned, including accesses through a byte view.
            // A reference can occupy a wider ABI slot than its Wasm address.
            void memory_access(type_symbol type, unsigned bytes, bool store) {
                host.uses_memory = true;
                const auto repr = representation(type);
                if (integer_width(type) > 64) {
                    if (store) { pop(); pop(); }
                    else {
                        const auto source = temporary(i32);
                        out.set(source);
                        out.literal(bytes); out.literal(1); out.call(host.allocate());
                        out.literal(8); out.u1(0x6a); out.tee(temporary(i32, SIZE_MAX - 3));
                        out.get(temporary(i32, SIZE_MAX - 3)); out.get(source);
                    }
                    out.literal(bytes); out.op(0xfc, 10); out.u(0); out.u(0);
                    return;
                }
                if (store) pop();
                pop();
                if (bytes == 1 || bytes == 2) {
                    if (store) out.mem(bytes == 1 ? 0x3a : 0x3b, 0);
                    else out.mem((bytes == 1 ? 0x2c : 0x2e) + (is_unsigned_integer(type) || type == type_symbol::boolean), 0);
                } else {
                    const auto cell = bytes == 8 && repr == i32 ? i64 : repr;
                    if (store && cell != repr) out.u1(0xad);
                    out.mem((store ? 0x36 : 0x28) + i32 - cell, 0);
                    if (!store && cell != repr) out.u1(0xa7);
                }
                if (!store) push(repr);
            }

            void element(opcode op, type_symbol type) {
                const auto repr = representation(type);
                const auto saved = op == opcode::store_element ? temporary(repr) : 0;
                if (op == opcode::store_element) { pop(); out.set(saved); }
                if (!stack.empty() && stack.back() == i64) check_address();
                pop();
                const auto bytes = stride(type);
                out.literal(bytes);
                out.call(host.address());
                if (op == opcode::element_address) return;
                if (op == opcode::store_element) { out.get(saved); push(repr); }
                memory_access(type, bytes, op == opcode::store_element);
            }

            // A wide scalar travels as an immutable address. Memory slots
            // still contain the actual little-endian bytes, never a pointer.
            void wide_literal(std::string_view decimal, unsigned bytes) {
                host.uses_memory = true;
                out.literal(first_address + host.data.size());
                std::vector<unsigned char> digits(bytes);
                const bool negative = decimal.starts_with('-');
                if (negative) decimal.remove_prefix(1);
                for (const auto c : decimal) {
                    unsigned carry = c - '0';
                    for (auto& digit : digits) {
                        carry += 10 * digit;
                        digit = carry;
                        carry >>= 8;
                    }
                }
                unsigned carry = negative;
                for (const auto digit : digits) {
                    carry += negative ? 255 - digit : digit;
                    host.data.u1(carry);
                    carry >>= 8;
                }
                host.data.align(8);
                require_size(first_address + host.data.size() <= max_pages * page);
            }

            void wide_integer(opcode op, type_symbol type) {
                using enum opcode;
                const auto a = temporary(i32, SIZE_MAX - 3);
                const auto b = temporary(i32, SIZE_MAX - 4);
                auto limb = [&](auto address, unsigned offset) { out.get(address); out.mem(0x29, 0, offset); };
                const auto bits = integer_width(type);
                if (op == narrow) {
                    out.mem(0x29, 0);
                    pop(); push(i64);
                    return;
                }
                if (op == widen) {
                    if (pop() == i32) out.u1(is_unsigned_integer(type) ? 0xad : 0xac);
                    out.set(temporary(i64));
                } else {
                    if (bits != 128) throw std::invalid_argument("Unsupported wide integer operation");
                    pop(); pop(); out.set(b); out.set(a);
                    if (op >= equal && op <= greater_equal) {
                        push(i32);
                        limb(a, 8); limb(b, 8); out.u1(0x51);
                        out.op(0x04, i32);
                        limb(a, 0); limb(b, 0); comparison(op, integer_type(64, true));
                        out.u1(0x05);
                        limb(a, 8); limb(b, 8); comparison(op, integer_type(64, is_unsigned_integer(type)));
                        out.u1(0x0b);
                        return;
                    }
                }
                push(i32);
                const auto dest = temporary(i32, SIZE_MAX - 5);
                out.literal(16); out.literal(1); out.call(host.allocate());
                out.literal(8); out.u1(0x6a); out.set(dest);
                if (op == widen) {
                    out.get(dest); out.get(temporary(i64)); out.mem(0x37, 0);
                    out.get(dest);
                    if (is_unsigned_integer(type)) out.literal(0, i64);
                    else { out.get(temporary(i64)); out.literal(63, i64); out.u1(0x87); }
                    out.mem(0x37, 0, 8);
                } else if (op == add || op == subtract) {
                    const auto low = temporary(i64);
                    const auto operation = op == add ? 0x7c : 0x7d;
                    out.get(dest); limb(a, 0); limb(b, 0); out.u1(operation); out.tee(low); out.mem(0x37, 0);
                    out.get(dest); limb(a, 8); limb(b, 8); out.u1(operation);
                    out.get(low); limb(a, 0); out.u1(op == add ? 0x54 : 0x56);
                    out.u1(0xad); out.u1(operation); out.mem(0x37, 0, 8);
                } else if (op == bit_or || op == bit_xor || op == bit_and) {
                    for (unsigned offset : { 0u, 8u }) {
                        out.get(dest); limb(a, offset); limb(b, offset);
                        out.u1(op == bit_or ? 0x84 : op == bit_xor ? 0x85 : 0x83);
                        out.mem(0x37, 0, offset);
                    }
                } else if (op == multiply) {
                    // Radix 2^32. Product + partial word + carry fits in one i64.
                    const auto carry = temporary(i64);
                    for (unsigned i = 0; i < 4; ++i) {
                        out.literal(0, i64); out.set(carry);
                        for (unsigned j = 0; i + j < 4; ++j) {
                            out.get(dest);
                            out.get(a); out.mem(0x35, 0, i * 4);
                            out.get(b); out.mem(0x35, 0, j * 4); out.u1(0x7e);
                            out.get(dest); out.mem(0x35, 0, (i + j) * 4); out.u1(0x7c);
                            out.get(carry); out.u1(0x7c); out.tee(carry); out.mem(0x3e, 0, (i + j) * 4);
                            out.get(carry); out.literal(32, i64); out.u1(0x88); out.set(carry);
                        }
                    }
                } else throw std::invalid_argument("Unsupported 128-bit operation");
                out.get(dest);
            }

            void emit(instruction item) {
                using enum opcode;
                const auto [op, type, index] = item;
                const auto repr = representation(type);
                const bool wide = repr == i64;
                if (op == widen && index == 128) return wide_integer(op, type);
                if (integer_width(type) > 64) {
                    if (op == constant || op == small_integer) {
                        push(i32);
                        if (op == small_integer) return wide_literal(std::to_string(index), stride(type));
                        const auto& literal = body.constants.at(index);
                        if (const auto* n = std::get_if<sized_integer>(&literal)) return wide_literal(n->decimal, stride(type));
                        return wide_literal(std::to_string(std::get<std::int32_t>(literal)), stride(type));
                    }
                    if (op == normalize) return;
                    if (op == narrow) {
                        wide_integer(op, type);
                        if (index <= 32) { pop(); push(i32); out.u1(0xa7); }
                        return;
                    }
                    if (op >= add && op <= greater_equal) return wide_integer(op, type);
                    if (op == negate || op == complement || op == to_double || op == to_float)
                        throw std::invalid_argument("Unsupported wide conversion or unary operation");
                }
                switch (op) {
                    case null_reference: push(i32); return out.literal(0);
                    case constant: push(repr); return this->constant(body.constants.at(index), type);
                    case small_integer: push(repr); return out.literal(index, repr);
                    case load: push(repr); return out.get(index);
                    case store: pop(); return out.set(index);
                    case load_static: push(repr); return out.op(0x23, index);
                    case store_static: pop(); return out.op(0x24, index);
                    case call: {
                        const auto& target = program.methods.at(index);
                        for (std::size_t i = 0; i < target.parameters.size(); ++i) pop();
                        push(representation(target.result));
                        if (const auto op = scalar_instruction(target)) return out.u1(*op);
                        return out.call(indices.at(index));
                    }
                    case thread_fence: return; // The module has no shared memory.
                    case checked_address: return check_address();
                    case load_memory: case store_memory: return memory_access(type, index, op == store_memory);
                    case copy_memory:
                        if (is_text(type)) {
                            const auto length = temporary(i32);
                            const auto data = temporary(i32, SIZE_MAX - 3);
                            out.set(length); out.set(data);
                            out.get(length); out.literal(stride(text_unit(type))); out.call(host.allocate());
                            out.tee(temporary(i32, SIZE_MAX - 4)); out.get(temporary(i32, SIZE_MAX - 4));
                            out.literal(8); out.u1(0x6a); out.get(data); out.get(length);
                            out.literal(stride(text_unit(type))); out.u1(0x6c);
                            out.op(0xfc, 10); out.u(0); out.u(0);
                            pop(); pop(); push(i32);
                            return;
                        }
                        host.uses_memory = true;
                        pop(); pop();
                        out.literal(index);
                        out.op(0xfc, 10); out.u(0); out.u(0);
                        return;
                    case allocate_bytes:
                    case new_array:
                        pop(); push(i32);
                        out.literal(op == allocate_bytes ? 1 : stride(type));
                        return out.call(host.allocate());
                    case load_element:
                    case store_element:
                    case element_address:
                    case load_text_unit: return element(op, type);
                    case text_boundary:
                        pop(); pop(); push(i32);
                        return out.call(host.text_boundary());
                    case text_slice:
                        pop(); pop(); pop(); push(i32);
                        return out.call(host.text_slice());
                    case array_length:
                        host.uses_memory = true;
                        pop(); push(i32);
                        return out.mem(0x28, 2);
                    case double_to_bits: pop(); push(i64); return out.u1(0xbd);
                    case bits_to_double: pop(); push(f64); return out.u1(0xbf);
                    case duplicate: {
                        const auto top = pop();
                        push(top); push(top);
                        const auto copy = temporary(top);
                        out.tee(copy); return out.get(copy);
                    }
                    case discard: pop(); return out.u1(0x1a);
                    case to_float:
                    case to_double: {
                        const bool single = op == to_float;
                        pop(); push(single ? f32 : f64);
                        if (is_floating(type)) return out.u1(single ? 0xb6 : 0xbb);
                        return out.u1((single ? 0xb2 : 0xb7) + wide * 2 + is_unsigned_integer(type));
                    }
                    case truncate_i32:
                    case truncate_i64:
                        pop(); push(op == truncate_i32 ? i32 : i64);
                        return out.op(0xfc, (op == truncate_i32 ? 0 : 4) + (repr == f64 ? 2 : 0));
                    case widen: pop(); push(i64); return out.u1(is_unsigned_integer(type) ? 0xad : 0xac);
                    case narrow: pop(); push(i32); return out.u1(0xa7);
                    case normalize: {
                        const auto shift = (wide ? 64u : 32u) - integer_width(type);
                        out.literal(shift, repr); out.u1(wide ? 0x86 : 0x74);
                        out.literal(shift, repr); return out.u1((wide ? 0x87 : 0x75) + is_unsigned_integer(type));
                    }
                    case negate:
                        if (is_floating(type)) return out.u1(repr == f32 ? 0x8c : 0x9a);
                        out.literal(-1, repr); return out.u1(wide ? 0x7e : 0x6c);
                    case complement: out.literal(-1, repr); return out.u1(wide ? 0x85 : 0x73);
                    case logical_not: return out.u1(0x45);
                    case add: case subtract: case multiply: case divide: case modulo:
                    case left_shift: case right_shift: case bit_and: case bit_or: case bit_xor:
                        pop(); pop(); push(repr);
                        return arithmetic(op, type);
                    case equal: case unequal: case less: case less_equal: case greater: case greater_equal:
                        pop(); pop(); push(i32);
                        return comparison(op, type);
                    default: throw std::logic_error("invalid WebAssembly instruction");
                }
            }

            std::size_t selector() { return temporary(i32, SIZE_MAX - 2); }

            void transfer(std::size_t next) {
                spill();
                out.literal(entry(next));
                out.set(selector());
            }

            bool emit_block(std::size_t start) {
                using enum opcode;
                for (std::size_t i = 0; i < stack.size(); ++i) out.get(temporary(stack[i], i));
                for (auto i = start; i < body.code.size(); ++i) {
                    const auto item = body.code[i];
                    if (i != start && targets.contains(i)) {
                        transfer(i);
                        return true;
                    }
                    if (item.op == label) continue;
                    if (item.op == trap || item.op == ret) {
                        out.u1(item.op == trap ? 0x00 : 0x0f);
                        return false;
                    }
                    if (item.op == jump) {
                        const auto next = labels.at(item.index);
                        if (next == i + 1) continue;
                        transfer(next);
                        return true;
                    }
                    if (item.op == if_true || item.op == if_false) {
                        pop();
                        const auto condition = temporary(i32);
                        out.set(condition);
                        spill();
                        auto yes = labels.at(item.index);
                        auto no = i + 1;
                        if (no < body.code.size() && body.code[no].op == jump) no = labels.at(body.code[no].index);
                        if (item.op == if_false) std::swap(yes, no);
                        out.literal(entry(yes)); out.literal(entry(no));
                        out.get(condition); out.u1(0x1b); // select
                        out.set(selector());
                        return true;
                    }
                    emit(item);
                }
                throw std::logic_error("missing WebAssembly terminator");
            }

        public:
            emitter(const module& program, const method& body, const std::vector<std::size_t>& indices, runtime& host) :
                program(program), body(body), indices(indices), host(host), result{ prototype(body) }, labels(body.labels, SIZE_MAX) {
                for (auto type : body.locals) result.locals.push_back(representation(type));
                for (std::size_t i = 0; i < body.code.size(); ++i) {
                    const auto item = body.code[i];
                    if (item.op == opcode::label) labels.at(item.index) = i;
                }
                for (std::size_t i = 0; i < body.code.size(); ++i) {
                    const auto item = body.code[i];
                    if (item.op == opcode::jump && labels.at(item.index) == i + 1) continue;
                    if (item.op == opcode::jump || item.op == opcode::if_true || item.op == opcode::if_false)
                        targets.insert(labels.at(item.index));
                }
            }

            function generate() {
                entry(0);
                // Discovery doubles as the work list. A back edge only needs
                // to check the already known stack shape of its destination.
                for (std::size_t i = 0; i < blocks.size(); ++i) {
                    stack = blocks[i].inputs;
                    const bool branches = emit_block(blocks[i].position);
                    blocks[i].branches = branches;
                    blocks[i].code = std::exchange(out, {});
                }
                auto& code = result.code;
                if (blocks.size() == 1 && !blocks.front().branches) {
                    code = std::move(blocks.front().code);
                    return std::move(result);
                }
                // br_table dispatches in constant time even for irreducible
                // graphs. The selector is a zero-initialized local on entry.
                code.op(0x03, empty);
                for (std::size_t i = 0; i < blocks.size(); ++i) code.op(0x02, empty);
                code.get(selector());
                code.op(0x0e, blocks.size());
                for (std::size_t i = 0; i < blocks.size(); ++i) code.u(i);
                code.u(blocks.size());
                for (std::size_t i = 0; i < blocks.size(); ++i) {
                    code.u1(0x0b);
                    code.append(blocks[i].code.bytes);
                    if (blocks[i].branches) code.op(0x0c, blocks.size() - i - 1);
                }
                code.u1(0x0b);
                code.u1(0x00);
                return std::move(result);
            }
        };

        bool exported(const method& body) {
            return body.kind == method_kind::function && !body.file_private;
        }

        // Start with the public ABI and the module initializer, then follow
        // actual calls. Unused library overloads must not require host imports.
        std::vector<bool> reachable(const module& program) {
            std::vector<bool> needed(program.methods.size());
            std::vector<std::size_t> work;
            auto visit = [&](std::size_t index) {
                if (needed.at(index)) return;
                needed[index] = true;
                work.push_back(index);
            };
            for (std::size_t i = 0; i < program.methods.size(); ++i) {
                const auto& body = program.methods[i];
                if (exported(body) || body.kind == method_kind::type_initializer) visit(i);
            }
            for (std::size_t i = 0; i < work.size(); ++i)
                for (const auto item : program.methods[work[i]].code)
                    if (item.op == opcode::call) visit(item.index);
            return needed;
        }

        void write_type(buffer& types, const signature& type) {
            types.u1(0x60);
            types.u(type.inputs.size());
            for (const auto input : type.inputs) types.u1(input);
            types.u(type.result != empty);
            if (type.result != empty) types.u1(type.result);
        }

        void write_global(buffer& globals, value type, std::size_t initial = 0) {
            globals.u1(type); globals.u1(1);
            if (type == f32 || type == f64) {
                globals.u1(type == f32 ? 0x43 : 0x44);
                globals.zeros(type == f32 ? 4 : 8);
            } else globals.literal(initial, type);
            globals.u1(0x0b);
        }
    }

    std::string wasm(const module& program) {
        const auto needed = reachable(program);
        std::vector<std::size_t> imports, definitions, exports;
        std::vector<std::size_t> indices(needed.size(), SIZE_MAX);
        std::optional<std::size_t> initializer;
        for (std::size_t i = 0; i < needed.size(); ++i) {
            if (!needed[i]) continue;
            const auto& body = program.methods[i];
            if (scalar_instruction(body)) continue;
            if (body.kind == method_kind::host_import) {
                indices[i] = imports.size();
                imports.push_back(i);
            } else {
                if (exported(body)) exports.push_back(i);
                if (body.kind == method_kind::type_initializer) initializer = i;
                definitions.push_back(i);
            }
        }
        for (std::size_t i = 0; i < definitions.size(); ++i) indices[definitions[i]] = imports.size() + i;

        runtime host{ imports.size() + definitions.size(), program.fields.size() };
        std::vector<function> functions;
        for (const auto index : definitions)
            functions.push_back(emitter(program, program.methods[index], indices, host).generate());
        for (auto& helper : host.helpers) functions.push_back(std::move(helper));

        buffer file;
        file.append(std::string_view("\0asm\1\0\0\0", 8));
        buffer types;
        types.u(imports.size() + functions.size());
        for (const auto index : imports) write_type(types, prototype(program.methods[index]));
        for (const auto& body : functions) write_type(types, body.type);
        file.section(1, types);

        if (!imports.empty()) {
            buffer names;
            names.u(imports.size());
            for (const auto index : imports) {
                names.blob("env"); names.blob(program.methods[index].name);
                names.op(0, indices[index]);
            }
            file.section(2, names);
        }

        buffer declarations;
        declarations.u(functions.size());
        for (std::size_t i = 0; i < functions.size(); ++i) declarations.u(imports.size() + i);
        file.section(3, declarations);

        const auto top = first_address + host.data.size();
        if (host.uses_memory) {
            buffer memory;
            memory.u(1); memory.u1(1);
            memory.u((top + page - 1) / page); memory.u(max_pages);
            file.section(5, memory);
        }
        if (!program.fields.empty() || host.allocation) {
            buffer globals;
            globals.u(program.fields.size() + host.allocation.has_value());
            for (const auto field : program.fields) write_global(globals, representation(field));
            if (host.allocation) write_global(globals, i32, top);
            file.section(6, globals);
        }

        buffer names;
        names.u(exports.size() + host.uses_memory);
        std::string memory_name = "memory";
        for (const auto index : exports) {
            const auto& name = program.methods[index].name;
            if (name == memory_name) memory_name = "$memory";
            names.blob(name); names.op(0, indices[index]);
        }
        if (host.uses_memory) { names.blob(memory_name); names.op(2, 0); }
        file.section(7, names);
        if (initializer) {
            buffer start;
            start.u(indices[*initializer]);
            file.section(8, start);
        }

        buffer code;
        code.u(functions.size());
        for (const auto& body : functions) body.write(code);
        file.section(10, code);
        if (host.data.size()) {
            buffer data;
            data.u(1); data.u(0); data.literal(first_address); data.u1(0x0b);
            data.blob(host.data.bytes);
            file.section(11, data);
        }
        return std::move(file.bytes);
    }
} // namespace mamba::managed
