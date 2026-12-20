#pragma once

#include "decision.h"

#include <algorithm>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace mamba::proof::cost {
    // A sum of products over independent input sizes. Keep incomparable terms
    // (n + m), but absorb constants and lower orders of the same variable.
    struct powers {
        unsigned polynomial = 0;
        unsigned logarithmic = 0;
        unsigned exponential = 0;
        bool operator==(const powers&) const = default;
    };

    using term = std::map<std::string, powers>;

    inline bool dominates(const term& a, const term& b) {
        for (const auto& [name, y] : b) {
            const auto it = a.find(name);
            if (it == a.end()) return false;
            const auto& x = it->second;
            if (std::tie(x.exponential, x.polynomial, x.logarithmic) < std::tie(y.exponential, y.polynomial, y.logarithmic)) return false;
        }
        return true;
    }

    struct growth {
        std::vector<term> terms;
        bool tight = true;
        bool known = true;

        static growth unknown() { return { {}, false, false }; }
        static growth one() { return { { term{} } }; }
        static growth variable(const std::string& name) { return { { term{ { name, { 1 } } } } }; }

        bool zero() const { return known && terms.empty(); }
        bool constant() const { return known && (zero() || terms.front().empty()); }
        bool operator==(const growth&) const = default;

        growth upper() const {
            auto result = *this;
            if (!zero()) result.tight = false;
            return result;
        }

        void add(term product) {
            for (const auto& x : terms) if (dominates(x, product)) return;
            std::erase_if(terms, [&](const auto& x) { return dominates(product, x); });
            if (terms.size() >= 12 || product.size() > 8) throw incomplete::budget;
            terms.push_back(std::move(product));
        }

        // Both sequential addition and the maximum of a finite set of
        // space bounds have the same order. A tight summand can discharge
        // an upper bound only if it dominates every term of that bound.
        friend growth operator+(const growth& a, const growth& b) {
            if (!a.known || !b.known) return unknown();
            if (a.zero()) return b;
            if (b.zero()) return a;
            auto result = a;
            for (const auto& t : b.terms) result.add(t);
            result.tight = (a.tight && b.tight) || (a.tight && result.terms == a.terms) || (b.tight && result.terms == b.terms);
            return result;
        }

        friend growth operator*(const growth& a, const growth& b) {
            if (a.zero() || b.zero()) return {};
            if (!a.known || !b.known) return unknown();
            growth result;
            result.tight = a.tight && b.tight;
            for (const auto& left : a.terms) {
                for (const auto& right : b.terms) {
                    auto product = left;
                    for (const auto& [key, power] : right) {
                        auto& x = product[key];
                        x.polynomial += power.polynomial;
                        x.logarithmic += power.logarithmic;
                        if (power.exponential && x.exponential) return unknown();
                        x.exponential += power.exponential;
                        if (x.polynomial > 64 || x.logarithmic > 64) throw incomplete::budget;
                    }
                    result.add(std::move(product));
                }
            }
            return result;
        }

        growth logarithm() const {
            if (!known || constant()) return *this;
            growth result;
            result.tight = tight;
            for (const auto& t : terms) {
                for (const auto& [key, power] : t) {
                    if (power.logarithmic && !power.polynomial && !power.exponential) return unknown();
                    result.add({ { key, power.exponential ? powers{ 1 } : powers{ 0, 1 } } });
                }
            }
            return result;
        }

        std::string display() const {
            if (!known) return "unknown";
            if (zero()) return "0";
            std::string result = tight ? "Θ(" : "O(";
            auto exponent = [](unsigned n) {
                if (n <= 1) return std::string{};
                if (n == 2) return std::string("²");
                if (n == 3) return std::string("³");
                return "^" + std::to_string(n);
            };
            for (const auto& t : terms) {
                if (&t != &terms.front()) result += " + ";
                if (t.empty()) result += "1";
                bool first = true;
                auto append = [&](std::string factor) {
                    if (!first) result += " * ";
                    result += factor;
                    first = false;
                };
                for (const auto& [key, p] : t) {
                    if (p.exponential) append(std::to_string(p.exponential) + "^" + key);
                    if (p.polynomial) append(key + exponent(p.polynomial));
                    if (p.logarithmic) append("log" + exponent(p.logarithmic) + " " + key);
                }
            }
            return result + ")";
        }
    };
} // namespace mamba::proof::cost
