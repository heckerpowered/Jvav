#include "decision.h"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>

namespace mamba::proof {
    using enum token_kind;

    std::size_t diagram::hash::operator()(const node& key) const noexcept {
        return key.variable * 0x9e3779b1u ^ key.low * 0x85ebca77u ^ key.high * 0xc2b2ae3du;
    }

    diagram::diagram(std::size_t limit) : remaining(limit * 24), capacity(limit) {
        nodes.push_back({ std::numeric_limits<unsigned>::max(), 0, 0 });
    }

    void diagram::step() {
        if (remaining == 0) throw incomplete::budget;
        --remaining;
    }

    unsigned diagram::variable(bit edge) const { return nodes[edge >> 1].variable; }

    bit diagram::make(unsigned index, bit low, bit high) {
        if (low == high) return low;
        // Canonicalize complementary nodes using a regular low edge.
        const auto flip = low & 1;
        const node key{ index, low ^ flip, high ^ flip };
        if (auto it = unique.find(key); it != unique.end()) return it->second ^ flip;
        if (nodes.size() >= capacity) throw incomplete::budget;
        const auto edge = static_cast<bit>(nodes.size() << 1);
        unique.emplace(key, edge);
        nodes.push_back(key);
        return edge ^ flip;
    }

    bit diagram::input(unsigned index) {
        // Also bounds recursion depth during Shannon expansion.
        if (index >= 512) throw incomplete::budget;
        return make(index, 0, 1);
    }

    bit diagram::choose(bit test, bit yes, bit no) {
        step();
        if (test == 0 || yes == no) return no;
        if (test == 1) return yes;
        if (test & 1) {
            test = invert(test);
            std::swap(yes, no);
        }
        if (yes == test) yes = 1;
        if (yes == invert(test)) yes = 0;
        if (no == test) no = 0;
        if (no == invert(test)) no = 1;
        if (yes == no) return yes;
        if (yes < 2 && no < 2) return test ^ no;

        const node key{ test, yes, no };
        if (auto it = choices.find(key); it != choices.end()) return it->second;
        const auto top = std::min({ variable(test), variable(yes), variable(no) });
        auto child = [&](bit edge, bool high) {
            const auto& n = nodes[edge >> 1];
            if (n.variable != top) return edge;
            return (high ? n.high : n.low) ^ (edge & 1);
        };
        const auto low = choose(child(test, false), child(yes, false), child(no, false));
        const auto high = choose(child(test, true), child(yes, true), child(no, true));
        const auto result = make(top, low, high);
        if (choices.size() >= capacity * 2) throw incomplete::budget;
        choices.emplace(key, result);
        return result;
    }

    diagram::model diagram::witness(bit predicate) const {
        if (!predicate) throw incomplete::invalid;
        std::array<bool, 512> assignment{};
        auto edge = predicate;
        while (edge > 1) {
            const auto& n = nodes[edge >> 1];
            const auto low = n.low ^ (edge & 1);
            if (low) edge = low;
            else {
                assignment[n.variable] = true;
                edge = n.high ^ (edge & 1);
            }
        }
        model result;
        result.values.resize(nodes.size());
        for (std::size_t i = 1; i < nodes.size(); ++i) {
            const auto& n = nodes[i];
            result.values[i] = result[assignment[n.variable] ? n.high : n.low];
        }
        return result;
    }

    word literal_bits(std::size_t width, bool is_signed, std::uint64_t bits) {
        word result{ std::vector<bit>(width), is_signed };
        for (std::size_t i = 0; i < std::min(width, std::size_t{64}); ++i)
            result.digits[i] = (bits >> i) & 1;
        return result;
    }

    word flag(bit value) { return { { value }, false }; }

    word word::cast(std::size_t size, bool is_signed) const {
        auto result = *this;
        result.digits.resize(size, sign());
        result.signed_type = is_signed;
        return result;
    }

    std::string word::show(const diagram::model& model) const {
        if (width() > 64) throw incomplete::unsupported;
        std::uint64_t bits = 0;
        for (auto i = width(); i > 0; --i) bits = (bits << 1) | model[digits[i - 1]];
        if (!model[sign()]) return std::to_string(bits);
        if (width() < 64) bits |= (~std::uint64_t{}) << width();
        return "-" + std::to_string(0 - bits);
    }

    word complement(word value) {
        for (auto& digit : value.digits) digit = invert(digit);
        return value;
    }

    word integers::select(bit test, const word& a, const word& b) {
        if (a.width() != b.width() || a.signed_type != b.signed_type) throw incomplete::invalid;
        auto result = a;
        for (std::size_t i = 0; i < a.width(); ++i)
            result.digits[i] = choose(test, a.digits[i], b.digits[i]);
        return result;
    }

    bit integers::same(const word& a, const word& b) {
        if (a.width() != b.width()) throw incomplete::invalid;
        bit mismatch = 0;
        for (std::size_t i = 0; i < a.width(); ++i)
            mismatch = either(mismatch, differ(a.digits[i], b.digits[i]));
        return invert(mismatch);
    }

    bit integers::zero(const word& x) {
        bit any = 0;
        for (auto digit : x.digits) any = either(any, digit);
        return invert(any);
    }

    decimal_bound integers::extremum(bit domain, const word& value, bool maximum) {
        if (!domain || !value.width() || value.width() > 64) throw incomplete::invalid;
        // Prefer the high bit at each position for the maximum, except
        // that a signed high bit has negative weight.
        std::uint64_t bits = 0;
        bool negative = false;
        for (auto i = value.width(); i > 0; --i) {
            const bool sign = i == value.width() && value.signed_type;
            const bool prefer_one = maximum != sign;
            const auto preferred = both(domain, value.digits[i - 1] ^ !prefer_one);
            if (preferred) domain = preferred;
            const bool set = preferred ? prefer_one : !prefer_one;
            if (sign) negative = set;
            bits = (bits << 1) | set;
        }
        if (!negative) return { bits, false };
        const auto mask = ~std::uint64_t{} >> (64 - value.width());
        return { (0 - bits) & mask, true };
    }

    bit integers::compare(token_kind op, const word& a, const word& b) {
        if (a.width() != b.width() || a.signed_type != b.signed_type) throw incomplete::invalid;
        if (op == double_equals || op == bang_equals) return same(a, b) ^ (op == bang_equals);
        if (op == greater || op == less_equals) return compare(less, b, a) ^ (op == less_equals);
        if (op != less && op != greater_equals) throw incomplete::unsupported;
        bit below = 0;
        for (std::size_t i = 0; i < a.width(); ++i) {
            const auto left = a.digits[i], right = b.digits[i];
            const bool sign = a.signed_type && i + 1 == a.width();
            below = choose(differ(left, right), sign ? left : right, below);
        }
        return below ^ (op == greater_equals);
    }

    arithmetic integers::add(const word& a, const word& b, bool subtract) {
        auto result = a;
        bit carry = subtract, into_sign = 0;
        for (std::size_t i = 0; i < a.width(); ++i) {
            const auto left = a.digits[i], right = b.digits[i] ^ subtract;
            const auto unequal = differ(left, right);
            result.digits[i] = differ(unequal, carry);
            into_sign = carry;
            carry = choose(unequal, carry, left);
        }
        return { std::move(result), a.signed_type ? differ(into_sign, carry) : carry ^ subtract };
    }

    arithmetic integers::negate(const word& x) {
        return add(literal_bits(x.width(), x.signed_type, 0), x, true);
    }

    word integers::shift_by(const word& value, unsigned count, bool left) {
        auto result = value;
        for (std::size_t i = 0; i < value.width(); ++i) {
            if (left) result.digits[i] = i < count ? 0 : value.digits[i - count];
            else result.digits[i] = i + count < value.width() ? value.digits[i + count] : value.sign();
        }
        return result;
    }

    arithmetic integers::shift(word value, const word& count, bool left) {
        const auto width = static_cast<unsigned>(value.width());
        bit overflow = 0;
        // The distance is the mathematical count modulo the left width.
        // A negative count contributes a negative weight for its sign bit.
        for (std::size_t i = 0; i < count.width(); ++i) {
            if (!count.digits[i]) continue;
            unsigned distance = (std::uint64_t{1} << i) % width;
            if (!distance) continue;
            if (count.signed_type && i + 1 == count.width()) distance = width - distance;
            if (!std::has_single_bit(width)) {
                // Non-power-of-two widths need reduction before shifting.
                // Handle constant counts here without approximating a variable count.
                if (count.digits[i] != 1) throw incomplete::unsupported;
                for (++i; i < count.width(); ++i) {
                    if (count.digits[i] > 1) throw incomplete::unsupported;
                    if (!count.digits[i]) continue;
                    const auto part = (std::uint64_t{1} << i) % width;
                    distance = (distance + (count.signed_type && i + 1 == count.width() ? width - part : part)) % width;
                }
                auto shifted = shift_by(value, distance, left);
                if (left) overflow = invert(same(shift_by(shifted, distance, false), value));
                return { std::move(shifted), overflow };
            }
            const auto shifted = shift_by(value, distance, left);
            if (left) overflow = either(overflow, both(count.digits[i], invert(same(shift_by(shifted, distance, false), value))));
            value = select(count.digits[i], shifted, value);
        }
        return { std::move(value), overflow };
    }

    arithmetic integers::multiply(const word& a, const word& b) {
        // Keep the full product to distinguish modular equality from a
        // mathematical identity. Accumulate the sparser multiplier.
        auto multiplicand = a.cast(2 * a.width(), a.signed_type);
        auto multiplier = b.cast(2 * a.width(), b.signed_type);
        if (std::ranges::count(multiplicand.digits, 0u) > std::ranges::count(multiplier.digits, 0u))
            std::swap(multiplicand, multiplier);
        auto product = literal_bits(multiplicand.width(), multiplicand.signed_type, 0);
        for (unsigned i = 0; i < multiplier.width(); ++i) {
            if (!multiplier.digits[i]) continue;
            auto part = shift_by(multiplicand, i, true);
            product = add(product, select(multiplier.digits[i], part, literal_bits(part.width(), part.signed_type, 0)), false).value;
        }
        auto result = product.cast(a.width(), a.signed_type);
        const auto overflow = invert(same(result.cast(product.width(), a.signed_type), product));
        return { std::move(result), overflow };
    }

    arithmetic integers::divide(const word& a, const word& b, bool remainder) {
        // Unsigned long division on magnitudes, then truncate towards zero.
        // For a constant divisor, retain only the necessary remainder bits.
        const auto x = a.sign() ? select(a.sign(), negate(a).value, a) : a;
        auto y = b.sign() ? select(b.sign(), negate(b).value, b) : b;
        y.signed_type = false; // abs(MIN) has the high bit set, but is positive.
        std::size_t significant = b.width();
        while (significant && !y.digits[significant - 1]) --significant;
        if (!significant) throw incomplete::partial;
        const auto divisor = y.cast(significant + 1, false);
        auto rest = literal_bits(divisor.width(), false, 0);
        auto quotient = literal_bits(a.width(), a.signed_type, 0);
        for (auto i = a.width(); i > 0; --i) {
            rest = shift_by(rest, 1, true);
            rest.digits.front() = x.digits[i - 1];
            const auto take = compare(greater_equals, rest, divisor);
            rest = select(take, add(rest, divisor, true).value, rest);
            quotient.digits[i - 1] = take;
        }
        if (remainder) {
            const auto magnitude = rest.cast(a.width(), a.signed_type);
            return { select(a.sign(), negate(magnitude).value, magnitude) };
        }
        const auto negative = differ(a.sign(), b.sign());
        return { select(negative, negate(quotient).value, quotient), both(quotient.sign(), invert(negative)) };
    }

    arithmetic integers::binary(token_kind op, const word& a, const word& b) {
        if (op == shift_left || op == shift_right) return shift(a, b, op == shift_left);
        if (a.width() != b.width() || a.signed_type != b.signed_type) throw incomplete::invalid;
        switch (op) {
            case plus: case minus: return add(a, b, op == minus);
            case star: return multiply(a, b);
            case slash: case percent: return divide(a, b, op == percent);
            case ampersand: case double_ampersand: case token_kind::pipe: case double_pipe: case hat: {
                auto result = a;
                for (std::size_t i = 0; i < a.width(); ++i) {
                    const auto x = a.digits[i], y = b.digits[i];
                    if (op == hat) result.digits[i] = differ(x, y);
                    else if (op == ampersand || op == double_ampersand) result.digits[i] = both(x, y);
                    else result.digits[i] = either(x, y);
                }
                return { std::move(result) };
            }
            default: return { flag(compare(op, a, b)) };
        }
    }
} // namespace mamba::proof
