#pragma once

#include "model.h"

#include <boost/multiprecision/cpp_int.hpp>

#include <algorithm>
#include <iterator>
#include <map>

namespace mamba::proof::algebra {
    using integer = boost::multiprecision::checked_int256_t;
    using id = std::size_t;
    using monomial = std::vector<id>;
    using polynomial = std::map<monomial, integer>;

    // Interning is local to one proof. Both sides use the same parameter
    // positions, regardless of spelling or the order of local declarations.
    enum class kind { number, parameter, sum, product };
    struct expression {
        kind op;
        integer value;
        std::vector<id> children;
        bool operator<(const expression& other) const {
            if (op != other.op) return op < other.op;
            if (value != other.value) return value < other.value;
            return children < other.children;
        }
    };

    class expressions {
        std::map<expression, id> nodes;
        std::vector<const expression*> by_id;
        std::map<id, polynomial> expanded;
        unsigned remaining = 8192;
        integer modulus;

        id intern(expression node) {
            const auto [it, inserted] = nodes.try_emplace(std::move(node), nodes.size());
            if (inserted) by_id.push_back(&it->first);
            return it->second;
        }

        std::vector<id> factors(id i) const {
            const auto& node = (*this)[i];
            if (node.op == kind::product) return node.children;
            return { i };
        }

        id product(std::vector<id> terms) {
            if (terms.empty()) return number(1);
            if (terms.size() == 1) return terms.front();
            if (terms.size() > 64) throw incomplete::budget;
            std::ranges::sort(terms);
            return intern({ kind::product, 0, std::move(terms) });
        }

        void add(polynomial& out, const monomial& term, const integer& coefficient) {
            step();
            if (term.size() > 32) throw incomplete::budget;
            auto& value = out[term];
            value += coefficient;
            if (modulus) {
                value %= modulus;
                if (value < 0) value += modulus;
            }
            if (!value) out.erase(term);
        }

    public:
        // Only identities can reduce coefficients modulo the result width.
        // Inequalities always use exact, checked coefficients.
        explicit expressions(unsigned width = 0) : modulus(width ? integer{1} << width : 0) {}

        const expression& operator[](id i) const { return *by_id.at(i); }

        void step() {
            if (!remaining) throw incomplete::budget;
            --remaining;
        }

        id number(integer n) { return intern({ kind::number, n, {} }); }
        id parameter(id i) { return intern({ kind::parameter, i, {} }); }

        id multiply(id left, id right) {
            if (left == number(0) || right == number(0)) return number(0);
            if (left == number(1)) return right;
            if (right == number(1)) return left;
            auto terms = factors(left);
            const auto rest = factors(right);
            terms.insert(terms.end(), rest.begin(), rest.end());
            return product(std::move(terms));
        }

        id sum(id left, id right) {
            if (left == number(0)) return right;
            if (right == number(0)) return left;
            // Extract shared factors without cancelling them. A nonzero
            // factor need not be invertible under wrapping arithmetic.
            auto a = factors(left), b = factors(right);
            std::vector<id> shared;
            std::ranges::set_intersection(a, b, std::back_inserter(shared));
            if (!shared.empty()) {
                auto rest = [&](const auto& terms) {
                    std::vector<id> result;
                    std::ranges::set_difference(terms, shared, std::back_inserter(result));
                    return product(std::move(result));
                };
                left = rest(a);
                right = rest(b);
            }
            // Keep an accumulated sum before a new term for display.
            const auto order = [&](id i) { return std::pair{ (*this)[i].op != kind::sum, i }; };
            if (order(left) > order(right)) std::swap(left, right);
            const auto inner = intern({ kind::sum, 0, { left, right } });
            return shared.empty() ? inner : multiply(product(std::move(shared)), inner);
        }

        id subtract(id left, id right) {
            return left == right ? number(0) : sum(left, multiply(number(-1), right));
        }

        // Expand only when structural comparison did not decide the goal.
        // Each distinct subexpression is expanded at most once.
        const polynomial& expand(id i, unsigned depth = 0) {
            if (depth >= 96) throw incomplete::budget;
            const auto [it, inserted] = expanded.try_emplace(i);
            auto& out = it->second;
            if (!inserted) return out;
            const auto& node = (*this)[i];
            if (node.op == kind::number) add(out, {}, node.value);
            else if (node.op == kind::parameter) add(out, { node.value.convert_to<id>() }, 1);
            else if (node.op == kind::sum) {
                for (const auto child : node.children)
                    for (const auto& [term, c] : expand(child, depth + 1)) add(out, term, c);
            } else {
                add(out, {}, 1);
                for (const auto child : node.children) {
                    polynomial next;
                    const auto& factor = expand(child, depth + 1);
                    for (const auto& [a, x] : out) {
                        for (const auto& [b, y] : factor) {
                            monomial term;
                            std::ranges::merge(a, b, std::back_inserter(term));
                            add(next, term, x * y);
                        }
                    }
                    out = std::move(next);
                    if (out.empty()) break;
                }
            }
            return out;
        }
    };

    // Twice the quadratic form in (1, x, y, ...). Exact Schur complements
    // certify a sum of squares. A zero pivot requires a zero row. Failure
    // merely leaves the goal to the other proof methods.
    inline bool sum_of_squares(const polynomial& p, std::size_t variables) {
        if (variables > 12) return false;
        const auto n = variables + 1;
        std::vector matrix(n, std::vector<integer>(n));
        for (const auto& [term, c] : p) {
            if (term.size() > 2) return false;
            const id a = term.empty() ? 0 : term[0] + 1;
            const id b = term.size() < 2 ? 0 : term[1] + 1;
            matrix[a][b] += c;
            matrix[b][a] += c;
        }
        integer previous = 1;
        for (id k = 0; k < n; ++k) {
            const auto pivot = matrix[k][k];
            if (pivot < 0) return false;
            if (!pivot) {
                for (id j = k + 1; j < n; ++j)
                    if (matrix[k][j]) return false;
                continue;
            }
            for (id i = k + 1; i < n; ++i) {
                for (id j = k + 1; j < n; ++j) {
                    const integer minor = pivot * matrix[i][j] - matrix[i][k] * matrix[k][j];
                    if (minor % previous) return false;
                    matrix[i][j] = minor / previous;
                }
            }
            previous = pivot;
        }
        return true;
    }
} // namespace mamba::proof::algebra
