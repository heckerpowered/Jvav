#pragma once

#include <code_analysis/parser/syntax_tree.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace mamba::proof {
    // A reduced ordered binary decision diagram. The low bit complements an
    // edge. Consequently equality of handles is equality for *all* inputs
    // of this query, and only the zero handle is unsatisfiable.
    using bit = std::uint32_t;
    constexpr bit invert(bit value) { return value ^ 1u; }

    enum class incomplete { unsupported, budget, cycle, invalid, partial };

    class diagram {
        struct node {
            unsigned variable;
            bit low, high;
            bool operator==(const node&) const = default;
        };
        struct hash {
            std::size_t operator()(const node& key) const noexcept;
        };
        std::vector<node> nodes;
        std::unordered_map<node, bit, hash> unique;
        std::unordered_map<node, bit, hash> choices;
        std::size_t remaining;
        std::size_t capacity;

        unsigned variable(bit edge) const;
        bit make(unsigned index, bit low, bit high);

    public:
        explicit diagram(std::size_t limit);
        void step();
        bit input(unsigned variable);
        bit choose(bit test, bit yes, bit no);
        bit both(bit a, bit b) { return choose(a, b, 0); }
        bit either(bit a, bit b) { return choose(a, 1, b); }
        bit differ(bit a, bit b) { return choose(a, invert(b), b); }

        // One entry per diagram node, in construction order. Every edge
        // can then be evaluated in constant time under the same assignment.
        struct model {
            std::vector<std::uint8_t> values;
            bool operator[](bit edge) const { return values[edge >> 1] ^ (edge & 1); }
        };
        model witness(bit predicate) const;
    };

    // Least significant bit first. Sign extension is a property of the
    // source value, even when casting into an unsigned destination.
    struct word {
        std::vector<bit> digits;
        bool signed_type = false;

        std::size_t width() const { return digits.size(); }
        bit sign() const { return signed_type ? digits.back() : 0; }
        word cast(std::size_t width, bool is_signed) const;
        std::string show(const diagram::model& model) const;
    };

    word literal_bits(std::size_t width, bool is_signed, std::uint64_t bits);
    word flag(bit value);
    word complement(word value);

    struct arithmetic {
        word value;
        bit overflow = 0;
    };

    class integers : public diagram {
        word shift_by(const word& value, unsigned count, bool left);
        arithmetic shift(word value, const word& count, bool left);
        arithmetic add(const word& a, const word& b, bool subtract);
        arithmetic multiply(const word& a, const word& b);
        arithmetic divide(const word& a, const word& b, bool remainder);

    public:
        using diagram::diagram;
        word select(bit test, const word& a, const word& b);
        bit same(const word& a, const word& b);
        bit zero(const word& x);
        decimal_bound extremum(bit domain, const word& value, bool maximum);
        bit compare(token_kind op, const word& a, const word& b);
        arithmetic negate(const word& x);
        arithmetic binary(token_kind op, const word& a, const word& b);
    };
} // namespace mamba::proof
