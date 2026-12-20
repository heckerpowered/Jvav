#include <code_generation/managed/instructions.h>
#include <messages.h>

#include <array>
#include <bit>
#include <stdexcept>

namespace mamba::managed::vm {
    namespace {
        using enum type_symbol;

        kind category(std::string_view name) {
            if (name == "int") return kind::i32;
            if (name == "long") return kind::i64;
            if (name == "float") return kind::f32;
            if (name == "double") return kind::f64;
            if (name == "ref" || name == "ref|returnAddress") return kind::reference;
            throw std::logic_error("unsupported JVM stack descriptor");
        }

        char array_family(type_symbol element) {
            if (is_reference_type(element)) return 'a';
            if (element == boolean || element == integer_type(8)) return 'b';
            if (element == char16 || element == integer_type(16, true)) return 'c';
            if (element == integer_type(16)) return 's';
            if (element == real) return 'd';
            return integer_width(element) > 32 ? 'l' : 'i';
        }

        // The catalog expresses dup/swap with A,B (one word) and X,Y
        // (two words). Neither group may split a long or a double.
        void rearrange(verifier& state) {
            struct group {
                std::array<value, 2> entries;
                unsigned size = 0;
            };
            std::array<group, 4> groups{};
            const auto& descriptor = *state.op.description;
            auto index = [](char symbol) { return symbol < 'X' ? symbol - 'A' : 2 + symbol - 'X'; };
            for (auto it = descriptor.pop.rbegin(); it != descriptor.pop.rend(); ++it) {
                if (*it == ' ') continue;
                auto& part = groups[index(*it)];
                const unsigned width = *it < 'X' ? 1 : 2;
                unsigned consumed = 0;
                while (consumed < width) {
                    const auto item = state.pop();
                    consumed += item.words();
                    if (consumed > width) state.mismatch();
                    part.entries[part.size++] = item;
                }
            }
            if (descriptor.push == "-") return;
            for (const char symbol : descriptor.push) {
                if (symbol == ' ') continue;
                const auto& part = groups[index(symbol)];
                for (auto i = part.size; i > 0; --i) state.push(part.entries[i - 1]);
            }
        }
    }

    void binder::bind_jvm() {
        const auto& row = *op.description;
        if (row.kind == "LOAD" || row.kind == "STORE" || row.kind == "INCREMENT") {
            const bool increment = row.kind == "INCREMENT";
            const bool implicit = row.operands == "-";
            arity(implicit ? 0 : increment ? 2 : 1);
            const auto slot = implicit ? name.substr(name.size() - 1) : std::string_view(args.front());
            const auto delta = increment ? integer(args[1], name == "iinc_w" ? 16 : 8) : 0;
            const auto access = increment ? slot_access::increment : row.kind == "LOAD" ? slot_access::load : slot_access::store;
            const auto expected = increment ? kind::i32 : category(row.kind == "LOAD" ? row.push : row.pop);
            const auto type = local(slot, slot_space::jvm, access, static_cast<std::int32_t>(delta), expected);
            if (type != void_type && representation(type).category != expected) reject(msg::managed_slot);
            return;
        }
        if (row.kind == "RETURN") {
            const auto result = env.body.result;
            if ((result == void_type) != (row.pop == "-")) reject(msg::managed_return);
            if (result != void_type && representation(result).category != category(row.pop)) reject(msg::managed_return);
            return finish();
        }
        if (row.kind == "BRANCH") return branch(row.operands == "offset:i16" ? 2 : 4, !name.starts_with("goto"));
        if (name == "tableswitch" || name == "lookupswitch") {
            if (args.empty()) reject(msg::managed_operand);
            branch_table table;
            table.labels.push_back(label(args[0]));
            if (name == "tableswitch") {
                if (args.size() < 3) reject(msg::managed_operand);
                const auto low = integer(args[1], 32);
                const auto high = low + static_cast<std::int64_t>(args.size() - 3);
                if (high > INT32_MAX) reject(msg::managed_operand);
                table.keys = { static_cast<std::int32_t>(low), static_cast<std::int32_t>(high) };
                for (const auto& target : args.subspan(2)) table.labels.push_back(label(target));
            } else {
                if (args.size() % 2 == 0) reject(msg::managed_operand);
                for (std::size_t i = 1; i < args.size(); i += 2) {
                    const auto key = static_cast<std::int32_t>(integer(args[i], 32));
                    if (!table.keys.empty() && key <= table.keys.back()) reject(msg::managed_operand);
                    table.keys.push_back(key);
                    table.labels.push_back(label(args[i + 1]));
                }
            }
            op.encoded.operand = std::move(table);
            op.falls_through = false;
            return;
        }
        if (name == "invokestatic") {
            op.lowered = call();
            return;
        }
        if (name == "getstatic" || name == "putstatic") {
            op.lowered = field(name == "putstatic");
            return;
        }
        if (name == "athrow") {
            op.falls_through = false;
            return arity(0);
        }
        if (name == "bipush" || name == "sipush") {
            arity(1);
            const unsigned width = name == "bipush" ? 1 : 2;
            op.encoded.operand = immediate{ static_cast<std::uint64_t>(integer(args[0], width * 8)), width };
            return;
        }
        if (name == "ldc" || name == "ldc_w" || name == "ldc2_w") {
            arity(1);
            const std::string_view spelling = args.front();
            const bool wide = name == "ldc2_w";
            const auto digits = spelling.substr(spelling.starts_with('-') || spelling.starts_with('+'));
            const bool hex = digits.starts_with("0x") || digits.starts_with("0X");
            if (spelling.starts_with('"')) {
                if (wide) reject(msg::managed_operand);
                op.encoded.operand = pool_literal{ literal(text(spelling)) };
                op.lowered.type = string;
            } else if (!wide && !digits.empty() && digits.front() != '.' && (digits.front() < '0' || digits.front() > '9')) {
                const auto target = type(spelling);
                if (!target.reference()) reject(msg::managed_operand);
                op.encoded.operand = target;
            } else if (!hex && spelling.find_first_of(".eE") != spelling.npos) {
                if (wide) {
                    op.encoded.operand = pool_literal{ literal(std::bit_cast<double>(floating(spelling, 64))) };
                    op.lowered.type = real;
                } else op.encoded.operand = immediate{ floating(spelling, 32), 4 };
            } else if (wide) {
                op.lowered.type = integer_type(64);
                op.encoded.operand = pool_literal{ literal(sized_integer{ op.lowered.type, std::to_string(integer(spelling, 64)) }) };
            } else {
                op.encoded.operand = pool_literal{ literal(static_cast<std::int32_t>(integer(spelling, 32))) };
                op.lowered.type = type_symbol::integer;
            }
            return;
        }
        if (name == "multianewarray") {
            arity(2);
            const auto array = type(args[0]).type;
            const auto dimensions = integer(args[1], 32);
            if (dimensions <= 0 || dimensions > array_rank(array)) reject(msg::managed_operand);
            op.encoded.operand = array_shape{ array, static_cast<unsigned>(dimensions) };
            return;
        }
        if (name == "newarray" || name == "anewarray" || name == "checkcast" || name == "instanceof") {
            arity(1);
            auto element = error;
            if (name == "newarray" && !args[0].empty() && args[0][0] >= '0' && args[0][0] <= '9') {
                switch (integer(args[0], 32)) {
                    case 4: element = boolean; break;
                    case 5: element = char16; break;
                    case 6:
                        // JVM single precision has no Jvav scalar declaration.
                        op.encoded.operand = immediate{ 6, 1 };
                        return;
                    case 7: element = real; break;
                    case 8: element = integer_type(8); break;
                    case 9: element = integer_type(16); break;
                    case 10: element = type_symbol::integer; break;
                    case 11: element = integer_type(64); break;
                    default: reject(msg::managed_operand);
                }
            } else element = type(args.front()).type;
            if (is_reference_type(element) != (name != "newarray")) reject(msg::managed_operand);
            if (name == "newarray" || name == "anewarray") {
                if (array_rank(element) == 255) reject(msg::managed_operand);
                op.lowered = { opcode::new_array, element };
            } else op.encoded.operand = element;
            return;
        }

        if (row.kind == "OPERATOR" || row.kind == "CONVERT" || row.kind == "STACK" || row.kind == "NOP" ||
            row.kind == "ARRAY_LOAD" || row.kind == "ARRAY_STORE" || row.kind == "MONITOR" ||
            (row.kind == "CONSTANT" && row.operands == "-")) return arity(0);
        reject(msg::managed_opcode);
    }

    void verifier::verify_jvm() {
        const auto& row = *op.description;
        if (row.kind == "STACK") return rearrange(*this);
        if (name == "aconst_null") return push(kind::null_reference);
        if (name == "athrow") return pop(kind::null_reference);
        if (const auto* shape = std::get_if<array_shape>(&op.encoded.operand)) {
            for (unsigned i = 0; i < shape->dimensions; ++i) pop(kind::i32);
            return push(representation(shape->type));
        }
        if (name == "ldc" || name == "ldc_w" || name == "ldc2_w") {
            if (std::holds_alternative<immediate>(op.encoded.operand)) return push(kind::f32);
            if (std::holds_alternative<metadata_type>(op.encoded.operand)) return push(kind::class_object);
            return push(representation(op.lowered.type));
        }
        if (name == "newarray") {
            pop(kind::i32);
            return push(kind::float_array);
        }
        if (name == "arraylength") {
            if (!stack.values.empty() && stack.values.back().category == kind::float_array) pop();
            else array();
            return push(kind::i32);
        }
        if (row.kind == "ARRAY_LOAD" || row.kind == "ARRAY_STORE") {
            const auto stored = row.kind == "ARRAY_STORE" ? std::optional{ pop() } : std::nullopt;
            pop(kind::i32);
            if (name.front() == 'f') {
                pop(kind::float_array);
                if (!stored) return push(kind::f32);
                if (stored->category != kind::f32) mismatch();
                return;
            }
            const auto element = array().type;
            if (array_family(element) != name.front()) mismatch();
            if (stored) {
                if (*stored != representation(element) && !(is_reference_type(element) && stored->category == kind::null_reference)) mismatch();
            } else push(representation(element));
            return;
        }
        if (name == "checkcast" || name == "instanceof") {
            pop(kind::reference);
            if (name == "checkcast") return push(representation(std::get<metadata_type>(op.encoded.operand)));
            return push(kind::i32);
        }

        // Arithmetic, conversions and branches have fixed stack signatures
        // in the standard library. Consume them from right to left.
        auto inputs = row.pop;
        while (!inputs.empty() && inputs != "-") {
            const auto separator = inputs.rfind(' ');
            pop(category(inputs.substr(separator + 1)));
            if (separator == inputs.npos) break;
            inputs = inputs.substr(0, separator);
        }
        if (row.push != "-") push(category(row.push));
    }
} // namespace mamba::managed::vm
