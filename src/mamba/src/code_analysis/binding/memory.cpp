#include <code_analysis/binding/allocation.h>
#include <code_analysis/binding/operations.h>
#include <code_analysis/assembly.h>
#include <code_analysis/binding/evaluation.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/binding/operators.h>
#include <code_analysis/binding/semantics.h>
#include <code_analysis/binding/value_sources.h>
#include <code_analysis/source_error.h>
#include <messages.h>
#include <code_analysis/binding/match.h>

#include "c_format.h"
#include "file_jobs.h"
#include "resource_states.h"
#include "incremental_analysis.h"
#include "../proof/induction.h"
#include "../proof/verify.h"

#include <boost/multiprecision/cpp_int.hpp>

#include <algorithm>
#include <deque>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace mamba {
    static std::string_view comparison_sign(token_kind op) {
        using enum token_kind;
        switch (op) {
            case less: return " < ";
            case less_equals: return " <= ";
            case greater: return " > ";
            case greater_equals: return " >= ";
            case double_equals: return " == ";
            case bang_equals: return " != ";
            default: throw std::logic_error("invalid contract comparison");
        }
    }

    std::string describe_condition(const compilation_context& context, symbol_id id, const comparison_contract& test) {
        const auto& params = std::get<function_symbol>(context[id].value).parameters;
        auto text = [&](const contract_operand& value) -> std::string {
            if (const auto* call = std::get_if<contract_call>(&value)) return call->spelling;
            if (const auto* index = std::get_if<std::size_t>(&value)) return context[params[*index]].name;
            if (const auto* n = std::get_if<decimal_bound>(&value)) return (n->negative ? "-" : "") + std::to_string(n->magnitude);
            return "result";
        };
        std::string result;
        if (test.guard) {
            if (test.guard->when_true) result += '!';
            result += context[params[test.guard->parameter]].name + " || ";
        }
        if (test.when_result_true) result += "!result || ";
        result += text(test.left);
        result += comparison_sign(test.operation);
        return result + text(test.right);
    }

    std::string describe_contract(const compilation_context& context, symbol_id id, const comparison_contract& test) {
        auto result = (test.postcondition ? "ensures " : test.safety ? "unsafe requires " : "requires ") + describe_condition(context, id, test);
        const auto& failures = context.files[id.file_index].contract_failures;
        if (test.failure.length) {
            if (const auto it = failures.find(test.failure.offset); it != failures.end()) result += " else throw " + exception_name(context, it->second);
        }
        return result;
    }

    void compilation_context::require_portable_storage(bool utf8_storage) const {
        const auto native = [&](type_symbol type) {
            while (has_array_storage(type)) type = element_type(type);
            if (utf8_storage && (is_text(type) || is_function_pointer(type) || is_native_type(type) || is_pointer(type) || is_fixed_array(type) || type == type_symbol::null_pointer)) return false;
            if (is_struct_type(type) && declarations.native_definition(type).closure_environment) return false;
            return native_memory(type) || (is_text(type) && type != type_symbol::string);
        };
        for (std::size_t file_index = 0; file_index < files.size(); ++file_index) {
            // Wasm lowers standard library functions on demand. Check those
            // functions in lowering, without rejecting unused native overloads.
            if (utf8_storage && module(file_index) == "$std") continue;
            const auto& file = files[file_index];
            auto unsupported = [&](source_span span) {
                if (utf8_storage) throw source_error(file_index, span, file.syntax.language(msg::wasm_storage));
                throw std::invalid_argument(file.syntax.language(msg::native_only));
            };
            for (const auto& symbol : file.symbols) {
                if (const auto* fn = std::get_if<function_symbol>(&symbol.value)) {
                    if (native(fn->return_type)) unsupported(symbol.name_span);
                    const auto* decl = std::get_if<function_declaration>(&file.syntax.tree[fn->declaration].value);
                    if (decl && decl->contracts.constant_time && decl->patterns.empty()) unsupported(symbol.name_span);
                }
                if (const auto* p = std::get_if<parameter_symbol>(&symbol.value); p && (native(p->type) || (!utf8_storage && p->borrow != borrow_kind::none)) &&
                    function_syntax(p->function).patterns.empty()) unsupported(symbol.name_span);
            }
            for (std::size_t i = 0; i < file.syntax.tree.nodes.size(); ++i) {
                if (!file.expression_for({ i })) continue;
                const auto& node = file.syntax.tree.nodes[i];
                // A null literal has no pointer storage in an optional test.
                // Check the destination too, including implicit pointer casts.
                const bool literal = std::holds_alternative<null_expression>(node.value);
                if (i < file.expressions.size() && file.expressions[i]) {
                    const auto& expr = *file.expressions[i];
                    for (auto type : { expr.type, expr.converted_type() })
                        if (!(literal && type == type_symbol::null_pointer) && native(type)) unsupported(node.span);
                }
                const auto* call = std::get_if<call_expression>(&node.value);
                if (const auto* item = std::get_if<subscript_expression>(&node.value);
                    !utf8_storage && item && file.expression_for(item->array) && is_text(file.expression_for(item->array)->type)) unsupported(node.span);
                if (!utf8_storage && call && text_instruction(call->instruction)) unsupported(node.span);
                if ((!utf8_storage && std::holds_alternative<layout_expression>(node.value)) || (call && (call->instruction == instruction_kind::fault_transfer || call->instruction == instruction_kind::native_syscall || call->instruction == instruction_kind::system_error || call->instruction == instruction_kind::link_address || call->instruction == instruction_kind::entry_address || (!utf8_storage && (call->instruction == instruction_kind::fastfail || call->instruction == instruction_kind::assume))))) unsupported(node.span);
            }
        }
    }
}

namespace mamba::detail {
    namespace {
        using enum token_kind;
        using key = std::size_t;
        constexpr key none = std::numeric_limits<key>::max();
        // Longer than local storage, shorter than static storage. A returned
        // view inherits the caller's actual lifetime at the call site.
        constexpr key caller_span = none - 1;
        // The native emitter retains a temporary or replaceable owner until function exit.
        constexpr key pinned_handle = caller_span - 1;

        // Offsets use mathematical integers. Scalar arithmetic is projected
        // back into the result type after each operation.
        using number_type = boost::multiprecision::int128_t;
        const number_type infinity = number_type(1) << 96;
        struct interval {
            number_type lo = -infinity;
            number_type hi = infinity;
            bool operator==(const interval&) const = default;
        };

        bool sequence(type_symbol type) {
            const auto base = optional_base(type);
            return is_text(base) || is_array_type(base) || is_fixed_array(base);
        }

        // Sequence facts count array elements or text code units.
        interval domain(type_symbol type) {
            const auto base = optional_base(type);
            if (is_text(base)) return { 0, domain(usize_type).hi };
            if (is_array_type(base)) return { 0, domain(scalar_array_element(element_type(base)) ? usize_type : type_symbol::integer).hi };
            if (is_fixed_array(base)) return { fixed_length(base), fixed_length(base) };
            if (type == type_symbol::boolean) return { 0, 1 };
            const auto width = integer_width(type);
            if (!width || width > 64) return {};
            const bool positive = is_unsigned_integer(type);
            const number_type limit = number_type(1) << (width - !positive);
            return { positive ? number_type(0) : -limit, limit - 1 };
        }

        number_type bound_value(decimal_bound value) {
            const number_type magnitude(value.magnitude);
            return value.negative ? -magnitude : magnitude;
        }

        interval bounds(const named_scalar& scalar) {
            auto limits = domain(scalar.base);
            if (scalar.lower) limits.lo = bound_value(*scalar.lower);
            if (scalar.upper) limits.hi = bound_value(*scalar.upper);
            return limits;
        }

        bool contains(interval outer, interval inner) {
            return outer.lo <= inner.lo && inner.hi <= outer.hi;
        }

        void validate_scalars(compilation_context& context) {
            for (const auto& scalar : context.declarations.scalars) {
                if (scalar.kind == scalar_kind::alias) continue;
                const auto type = scalar.base;
                if (scalar.distinct()) {
                    if (is_integer(type) || is_floating(type)) continue;
                } else {
                    const auto range = bounds(scalar);
                    if (is_integer(type) && integer_width(type) <= 64 && (scalar.lower || scalar.upper) &&
                        range.lo <= range.hi && contains(domain(type), range)) continue;
                }
                auto& file = context.files[scalar.file_index];
                const auto span = file.syntax.tree.nodes[scalar.node_index].span;
                file.binding_diagnostics.push_back({ span, file.syntax.language(scalar.distinct() ? msg::invalid_distinct : msg::invalid_range) });
            }
        }

        interval sum(interval a, interval b, bool subtract = false) {
            if (subtract) b = { -b.hi, -b.lo };
            return { a.lo + b.lo, a.hi + b.hi };
        }

        interval product(interval a, interval b) {
            // The full unsigned 64-bit product fits in int128_t's 128 magnitude bits.
            const auto [lo, hi] = std::minmax({ a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi });
            return { lo, hi };
        }

        interval wrapped(interval value, interval limits) {
            if (value.lo > value.hi) return limits;
            if (contains(limits, value)) return value;
            const number_type modulus = limits.hi - limits.lo + 1;
            if (value.hi - value.lo >= modulus) return limits;
            number_type start = (value.lo - limits.lo) % modulus;
            if (start < 0) start += modulus;
            start += limits.lo;
            const number_type end = start + (value.hi - value.lo);
            return end > limits.hi ? limits : interval{ start, end };
        }

        interval quotient(interval a, interval b, interval limits) {
            // On normal exits the divisor is nonzero. Split at zero since
            // the closest values to zero may give the largest quotients.
            interval result{ limits.hi, limits.lo };
            auto include = [&](number_type divisor) {
                if (!divisor) return;
                for (number_type n : { a.lo, a.hi }) {
                    const number_type q = n / divisor;
                    if (q > limits.hi) {
                        // Signed minimum / -1 wraps. Its neighbour need not.
                        result.lo = limits.lo;
                        result.hi = a.lo == a.hi ? std::max(result.hi, limits.lo) : limits.hi;
                    } else {
                        result.lo = std::min(result.lo, q);
                        result.hi = std::max(result.hi, q);
                    }
                }
            };
            include(b.lo);
            include(b.hi);
            if (b.lo <= -2 && b.hi >= -1 && a.lo == limits.lo) include(-2);
            if (b.lo < 0 && b.hi >= 0) include(-1);
            if (b.lo <= 0 && b.hi > 0) include(1);
            return result.lo <= result.hi ? result : limits;
        }

        interval remainder(interval a, interval b, interval limits) {
            const number_type magnitude = std::max(number_type(-b.lo), b.hi);
            if (!magnitude) return limits;
            const number_type bound = magnitude - 1;
            return { std::max(number_type(-bound), std::min(number_type(0), a.lo)),
                     std::min(bound, std::max(number_type(0), a.hi)) };
        }

        interval bitwise(token_kind op, interval a, interval b, interval limits) {
            if (op == ampersand) {
                if (a.lo >= 0) limits = { 0, std::min(limits.hi, a.hi) };
                if (b.lo >= 0) limits = { 0, std::min(limits.hi, b.hi) };
                return limits;
            }
            if (a.lo < 0 || b.lo < 0) return limits;
            const auto high = std::max(a.hi, b.hi);
            const number_type mask = high == 0 ? 0 : (number_type(1) << (boost::multiprecision::msb(high) + 1)) - 1;
            return { op == token_kind::pipe ? std::max(a.lo, b.lo) : number_type(0), mask };
        }

        using field_path = std::vector<key>;

        bool has_field_prefix(const field_path& path, const field_path& prefix) {
            return prefix.size() <= path.size() && std::equal(prefix.begin(), prefix.end(), path.begin());
        }

        struct address {
            key root = none;
            interval offset{ 0, 0 };
            number_type length = -1;
            key count = none; // Dynamic length supplied by an explicit contract.
            key lifetime = none; // Last syntax node of the enclosing scope.
            bool null = false;
            bool bounded = false;
            unsigned cv = 0;
            bool inside = false; // Proven interior position of a dynamic range.
            // A range promised for one operation does not grant the other.
            bool readable = true;
            bool writable = true;
            std::uint64_t alignment = 1;
            bool nonnull = false;
            field_path path{};
            bool rebased = false; // The offset now refers to a subrange, not the original storage.
            key allocation_owner = none; // Direct element operation only, never an escaping address.
            // A field path omits array indices and can name overlapping union views.
            bool shared_path = false;
            // A void pointer or address-sized integer has no element type,
            // but an opaque round trip must retain the unit of its extent.
            std::size_t erased_stride = 0;
            // Remember the object type across address-only conversions. A
            // differently typed pointer is a value, not evidence of a live T.
            type_symbol storage_element = type_symbol::error;
            std::optional<std::uint64_t> literal_address;
            std::size_t trailing_bytes = 0; // Excluded from the current whole-element count.
            std::optional<evaluation_result::pointer_origin> origin;
            void remember_element(type_symbol pointer) {
                if (storage_element == type_symbol::error && pointee(pointer) != type_symbol::void_type)
                    storage_element = pointee(pointer);
            }

            bool operator==(const address&) const = default;
        };

        enum class ownership { unknown, held, released, mixed };

        std::optional<std::uint64_t> exact_size(const interval& range) {
            if (range.lo != range.hi || range.lo < 0 || range.hi > UINT64_MAX) return {};
            return static_cast<std::uint64_t>(range.lo);
        }

        // Only the immutable binding of the original return value can prove
        // a release. Copies of the raw pointer never duplicate this proof.
        struct allocation {
            std::optional<std::uint64_t> length;
            key count = none;
            bool live = true;
            bool requires_nonnull = false;
            std::vector<std::uint64_t> initialized;
            bool operator==(const allocation&) const = default;

            bool can_read(const interval& offset) const {
                const auto index = exact_size(offset);
                return index && std::ranges::contains(initialized, *index);
            }

            void record_write(const interval& offset) {
                const auto index = exact_size(offset);
                if (index && !std::ranges::contains(initialized, *index)) initialized.push_back(*index);
            }

            void intersect(const allocation& other) {
                if (length != other.length) length.reset();
                if (count != other.count) count = none;
                live &= other.live;
                requires_nonnull |= other.requires_nonnull;
                std::erase_if(initialized, [&](auto i) { return !std::ranges::contains(other.initialized, i); });
            }
        };

        struct resource_transition {
            key call = none;
            bool confirmed = false;

            bool operator==(const resource_transition&) const = default;

            void merge(resource_transition other) {
                call = std::min(call, other.call);
                confirmed &= other.confirmed;
            }
        };

        // A base and a derived class can both declare a field at index zero.
        using sequence_path = std::vector<std::pair<type_symbol, key>>;

        struct field_bounds {
            std::uint64_t minimum_length = 0;
            // These locals have been compared directly with the field's length.
            // Their lower bounds are checked separately at the subscript.
            std::set<key> indices;

            void intersect(const field_bounds& other) {
                minimum_length = std::min(minimum_length, other.minimum_length);
                std::erase_if(indices, [&](key id) { return !other.indices.contains(id); });
            }

            bool operator==(const field_bounds&) const = default;
        };

        // Absent means the interval alone is known. An empty set means
        // that the path excluded every previously possible value.
        using constant_choices = std::optional<std::vector<decimal_bound>>;

        struct fact {
            interval range;
            key below = none; // A strict upper bound, either a count or array.length.
            address ptr;
            // Identities refer only to immutable snapshots of parameters at
            // entry. Overwriting a parameter cannot change an earlier copy.
            key origin = none;
            std::vector<std::pair<token_kind, key>> relations;
            std::optional<number_type> excluded;
            constant_choices constants;
            // Keep the original integer domain across copies and lossless
            // widening. The actual range remains available for proofs.
            type_symbol widened_from = type_symbol::error;
            // Inside a body the linear parameter is a local symbol index.
            std::optional<linear_result> linear;
            std::vector<key> alternatives;
            std::optional<interval> element_lengths;
            // An optional pointer may be present and still contain a null address.
            std::optional<bool> present;
            // Only store pointer leaves. A recursive link ends at the address
            // of another object, so cycles never expand into recursive facts.
            std::map<field_path, address> links{};
            key unknown_link_lifetime = none;
            // Copies share an identity until a write or join loses its origin.
            key resource = none;
            ownership access = ownership::unknown;
            std::optional<allocation> storage{};
            key acquired_at = none;
            // A failed close may leave the handle open. Keep attempts
            // distinct from successful closes, including across aliases.
            std::array<resource_transition, std::size(detail::resource_states)> unavailable{};
            key resource_status = none;

            // Live local differences, distinct from relations to immutable
            // entry values. Keep only x <= y + d for d in {-1, 0, 1}.
            std::map<key, int> distances;
            key span_extent = none; // Entry value captured when constructing the span.
            // The exact usize sum, including unsigned wrap, was checked against this sequence.
            std::optional<std::pair<key, std::uint64_t>> offset_bound;
            std::map<sequence_path, field_bounds> sequence_fields;

            void record_widening(type_symbol from, type_symbol to) {
                if (widened_from != type_symbol::error || !is_integer(from) || !is_integer(to)) return;
                if (integer_width(from) < integer_width(to) && (is_unsigned_integer(from) || !is_unsigned_integer(to)))
                    widened_from = from;
            }

            key untracked_lifetime() const {
                return links.empty() ? ptr.lifetime : unknown_link_lifetime;
            }
            bool operator==(const fact&) const = default;
        };
        using state = std::unordered_map<key, fact>;

        token_kind reversed(token_kind op) {
            switch (op) {
                case less: return greater;
                case greater: return less;
                case less_equals: return greater_equals;
                case greater_equals: return less_equals;
                default: return op;
            }
        }

        std::optional<token_kind> negated(token_kind op) {
            switch (op) {
                case less: return greater_equals;
                case less_equals: return greater;
                case greater: return less_equals;
                case greater_equals: return less;
                case bang_equals: return double_equals;
                case double_equals: return bang_equals;
                default: return {};
            }
        }

        void restrict_value(fact& value, token_kind op, const fact& other) {
            const auto limit = other.range;
            const int strict = op == less || op == greater;
            if (op == less || op == less_equals || op == double_equals)
                value.range.hi = std::min(value.range.hi, number_type(limit.hi - strict));
            if (op == greater || op == greater_equals || op == double_equals)
                value.range.lo = std::max(value.range.lo, number_type(limit.lo + strict));
            if (op == bang_equals && limit.lo == limit.hi) {
                if (value.excluded != 0) value.excluded = limit.lo;
                if (value.range.lo == limit.lo) ++value.range.lo;
                if (value.range.hi == limit.lo) --value.range.hi;
            }
            // Apply the branch before joining paths. A later assignment on
            // another path can expand the interval past an excluded value.
            if (value.constants) {
                std::erase_if(*value.constants, [&](decimal_bound n) {
                    const auto v = bound_value(n);
                    return v < value.range.lo || v > value.range.hi || (op == bang_equals && limit.lo == v && limit.hi == v);
                });
            }
            if (other.origin != none) {
                const auto relation = std::pair{ op, other.origin };
                if (!std::ranges::contains(value.relations, relation)) value.relations.push_back(relation);
            }
        }

        // Compose a non-increasing operation with the input's upper bounds.
        // Strictness survives either strict edge, including through copies.
        void constrain_upper(fact& result, const fact& input, bool strict) {
            restrict_value(result, strict ? less : less_equals, input);
            for (auto [op, origin] : input.relations) {
                if (op != less && op != less_equals && op != double_equals) continue;
                const auto relation = std::pair{ strict || op == less ? less : less_equals, origin };
                if (!std::ranges::contains(result.relations, relation)) result.relations.push_back(relation);
            }
        }

        bool related(const fact& left, token_kind op, key origin) {
            if (origin == none) return false;
            const auto knows = [&](token_kind test) {
                return std::ranges::contains(left.relations, std::pair{ test, origin });
            };
            const bool equal = left.origin == origin || knows(double_equals);
            if (op == less_equals && (equal || knows(less))) return true;
            if (op == greater_equals && (equal || knows(greater))) return true;
            if (op == bang_equals && (knows(less) || knows(greater))) return true;
            return (op == double_equals && equal) || knows(op);
        }

        void join_relations(fact& value, const fact& incoming) {
            // At a join, x == n on one path and x < n on another still imply x <= n.
            decltype(value.relations) common;
            auto retain = [&](token_kind op, key origin) {
                if (!related(incoming, op, origin)) {
                    if ((op != less && op != double_equals) || !related(incoming, less_equals, origin)) return;
                    op = less_equals;
                }
                const auto relation = std::pair{ op, origin };
                if (!std::ranges::contains(common, relation)) common.push_back(relation);
            };
            for (auto [op, origin] : value.relations) retain(op, origin);
            if (value.origin != none && value.origin != incoming.origin) retain(double_equals, value.origin);
            value.relations = std::move(common);
        }

        bool proves(const fact& left, token_kind op, const fact& right) {
            if (related(left, op, right.origin) || related(right, reversed(op), left.origin)) return true;
            const auto a = left.range;
            const auto b = right.range;
            switch (op) {
                case less: return a.hi < b.lo;
                case less_equals: return a.hi <= b.lo;
                case greater: return a.lo > b.hi;
                case greater_equals: return a.lo >= b.hi;
                case double_equals: return a.lo == a.hi && a == b;
                case bang_equals: return a.hi < b.lo || b.hi < a.lo ||
                    (b.lo == b.hi && left.excluded == b.lo) || (a.lo == a.hi && right.excluded == a.lo);
                default: return false;
            }
        }

        fact operand(const contract_operand& term, std::span<const fact> arguments, const fact& result) {
            if (const auto* literal = std::get_if<decimal_bound>(&term)) {
                const auto value = bound_value(*literal);
                return { { value, value } };
            }
            if (const auto* index = std::get_if<key>(&term)) return *index < arguments.size() ? arguments[*index] : fact{};
            // A call must be proved from its definition by the symbolic evaluator.
            if (std::holds_alternative<contract_call>(term)) return {};
            return result;
        }

        void merge(interval& old, interval next, interval limits, bool widen) {
            if (next.lo < old.lo) old.lo = widen ? limits.lo : next.lo;
            if (next.hi > old.hi) old.hi = widen ? limits.hi : next.hi;
        }

        decimal_bound literal(number_type value) {
            return { static_cast<std::uint64_t>(value < 0 ? -value : value), value < 0 };
        }

        // Keep small, complete alternatives across branches and calls. A
        // singleton needs no allocation until it meets a different value.
        void join_constants(constant_choices& choices, interval prior, const fact& incoming) {
            if (!choices && (prior.lo != prior.hi || prior == incoming.range)) return;
            if (!incoming.constants && incoming.range.lo != incoming.range.hi) {
                choices.reset();
                return;
            }
            if (!choices) choices.emplace().push_back(literal(prior.lo));
            auto append = [&](decimal_bound n) {
                if (!std::ranges::contains(*choices, n)) choices->push_back(n);
            };
            if (incoming.constants) {
                for (const auto n : *incoming.constants) append(n);
            } else append(literal(incoming.range.lo));
            if (choices->size() > 4) choices.reset();
            else std::ranges::sort(*choices, {}, bound_value);
        }

        fact constant(number_type n) { return { { n, n } }; }

        bool proves_comparison(const fact& left, token_kind op, const fact& right) {
            if ((left.constants && left.constants->empty()) || (right.constants && right.constants->empty())) return false;
            if (proves(left, op, right)) return true;
            if (!left.constants && !right.constants) return false;

            // An interval can include gaps, e.g. a fee of either 0 or 800.
            // A comparison must hold for every remaining pair of choices.
            auto every = [](const fact& value, auto test) {
                if (!value.constants) return test(value);
                return std::ranges::all_of(*value.constants, [&](decimal_bound n) {
                    return test(constant(bound_value(n)));
                });
            };
            return every(left, [&](const fact& a) {
                return every(right, [&](const fact& b) { return proves(a, op, b); });
            });
        }

        fact sized_value(interval length) {
            fact result{ length };
            if (length.lo == length.hi) result.ptr.length = length.lo;
            return result;
        }

        std::optional<linear_result> linear_form(const fact& input, type_symbol type) {
            if (input.origin != none) return linear_result{ input.origin, 1, 0, type };
            if (input.linear && input.linear->arithmetic_type == type) return input.linear;
            return {};
        }

        std::optional<linear_result> transform(const fact& input, type_symbol type, number_type factor, number_type offset) {
            auto form = linear_form(input, type);
            if (!form || !factor) return {};
            const number_type a = factor * form->coefficient;
            const number_type b = factor * form->offset + offset;
            const auto fits = [](number_type n) { return n >= INT64_MIN && n <= INT64_MAX; };
            if (!fits(a) || !fits(b)) return {};
            form->coefficient = static_cast<std::int64_t>(a);
            form->offset = static_cast<std::int64_t>(b);
            return form;
        }

        std::vector<key> origins(const fact& value) {
            if (value.origin != none) return { value.origin };
            return value.alternatives;
        }

        void join_origins(fact& value, const fact& incoming) {
            if (value.origin == incoming.origin && value.alternatives == incoming.alternatives) return;
            auto choices = origins(value);
            const auto other = origins(incoming);
            value.origin = none;
            value.alternatives.clear();
            if (choices.empty() || other.empty()) return;
            for (auto id : other) if (!std::ranges::contains(choices, id)) choices.push_back(id);
            value.alternatives = std::move(choices);
        }

        // Join only normal returns. A comparison can escape the function
        // only if every return establishes it against the same entry value.
        struct return_facts {
            std::optional<interval> range;
            constant_choices constants;
            bool nonzero = true;
            bool only_parameters = true;
            std::vector<key> returned;
            std::vector<comparison_contract> comparisons;
            std::vector<fact> on_true;
            std::optional<linear_result> linear;
            std::optional<interval> lengths;
            std::vector<std::pair<key, bool>> length_sources;

            void observe(const fact& result, std::span<const fact> entry) {
                if (!range) {
                    for (key i = 0; i < entry.size(); ++i) {
                        if (entry[i].origin == none) continue;
                        for (auto op : { less_equals, greater_equals })
                            comparisons.push_back({ true, result_operand{}, op, i });
                    }
                    range = result.range;
                    constants = result.constants;
                    linear = result.linear;
                } else {
                    join_constants(constants, *range, result);
                    merge(*range, result.range, {}, false);
                    if (linear != result.linear) linear.reset();
                }
                nonzero &= proves(result, bang_equals, constant(0));
                std::erase_if(comparisons, [&](const auto& test) {
                    return !proves(result, test.operation, entry[std::get<key>(test.right)]);
                });
                const auto choices = origins(result);
                if (choices.empty()) only_parameters = false;
                for (auto id : choices) {
                    const auto it = std::ranges::find(entry, id, &fact::origin);
                    if (it == entry.end()) only_parameters = false;
                    else if (!std::ranges::contains(returned, key(it - entry.begin()))) returned.push_back(it - entry.begin());
                }
            }

            void observe_length(const fact& result, std::span<const fact> inputs) {
                if (!lengths) {
                    lengths = result.range;
                    for (key i = 0; i < inputs.size(); ++i)
                        if (inputs[i].origin != none) length_sources.emplace_back(i, true);
                } else merge(*lengths, result.range, {}, false);
                std::erase_if(length_sources, [&](const auto& source) {
                    return !proves(result, less_equals, inputs[source.first]);
                });
                for (auto& [index, equal] : length_sources) equal &= proves(result, double_equals, inputs[index]);
            }

            void observe_true(std::vector<fact> values) {
                if (on_true.empty()) on_true = std::move(values);
                else for (key i = 0; i < values.size(); ++i) {
                    merge(on_true[i].range, values[i].range, {}, false);
                    if (on_true[i].excluded != values[i].excluded) on_true[i].excluded.reset();
                }
            }

            void publish(inferred_contracts& output, const function_contracts& declared, interval limits, std::span<const fact> entry, std::span<const comparison_contract> proved_relations) const {
                auto add = [&](comparison_contract test) {
                    if (!std::ranges::contains(declared.conditions, test)) output.conditions.push_back(test);
                };
                auto bounds_for = [&](contract_operand term, interval value, interval base, bool excludes_zero, bool conditional) {
                    if (!contains(base, value) || value.lo > value.hi) return;
                    auto bound = [&](token_kind op, number_type n) {
                        add({ true, term, op, literal(n), {}, {}, conditional });
                    };
                    if (value.lo == value.hi) bound(double_equals, value.lo);
                    else {
                        if (value.lo > base.lo) bound(greater_equals, value.lo);
                        if (value.hi < base.hi) bound(less_equals, value.hi);
                        if (excludes_zero && value.lo < 0 && value.hi > 0) bound(bang_equals, 0);
                    }
                };
                if (range) {
                    bounds_for(result_operand{}, *range, limits, nonzero, false);
                    if (constants) output.returned_constants = *constants;
                    for (const auto& test : proved_relations) add(test);
                    for (key i = 0; i < comparisons.size(); ++i) {
                        auto test = comparisons[i];
                        if (std::ranges::contains(proved_relations, test.right, &comparison_contract::right)) continue;
                        if (i + 1 < comparisons.size() && comparisons[i + 1].right == test.right) {
                            test.operation = double_equals;
                            ++i;
                        }
                        add(test);
                    }
                    if (only_parameters) {
                        output.returned_parameters = returned;
                        std::ranges::sort(output.returned_parameters);
                    }
                    if (linear && range->lo != range->hi) {
                        const auto it = std::ranges::find(entry, linear->parameter, &fact::origin);
                        if (it != entry.end()) {
                            output.linear = linear;
                            output.linear->parameter = it - entry.begin();
                        }
                    }
                }
                if (lengths && contains(limits, *lengths) && lengths->lo <= lengths->hi &&
                    (*lengths != limits || !length_sources.empty())) {
                    length_result size{ static_cast<std::uint64_t>(lengths->lo), {}, {} };
                    if (lengths->hi < limits.hi || lengths->lo == lengths->hi)
                        size.maximum = static_cast<std::uint64_t>(lengths->hi);
                    for (const auto& [index, equal] : length_sources) {
                        if (!equal && (size.parameter || lengths->hi == 0)) continue;
                        size.parameter = index;
                        size.equal = equal;
                    }
                    output.length = size;
                }
                for (key i = 0; i < on_true.size(); ++i) {
                    if (entry[i].origin == none) continue;
                    bounds_for(i, on_true[i].range, entry[i].range, on_true[i].excluded == 0, true);
                }
            }
        };

        // Lexical lifetimes and address exposure are independent of the
        // calling context. Index them once even for specialized calls.
        struct file_layout {
            compilation_unit_result& source;
            std::unordered_map<key, key> scopes;
            std::unordered_set<key> exposed;

            bool ready = false;

            explicit file_layout(compilation_unit_result& source) : source(source) {}

            const file_layout& prepare(const compilation_context& context) {
                if (ready) return *this;
                const auto& tree = source.syntax.tree;
                // Postorder makes the first enclosing block the shortest lifetime.
                auto local = [&](node_id node, key owner) {
                    if (std::holds_alternative<variable_declaration>(tree[node].value)) {
                        if (auto id = source.symbol_for(node)) scopes.emplace(id->index, owner);
                    }
                };
                for (key i = 0; i < tree.nodes.size(); ++i) {
                    const auto& syntax = tree.nodes[i].value;
                    if (const auto* call = std::get_if<call_expression>(&syntax); call && iteration_instruction(call->instruction)) {
                        local(call->arguments.front(), i);
                    } else if (const auto* block = std::get_if<block_statement>(&syntax)) {
                        for (auto statement : block->statements) local(statement, i);
                    } else if (const auto* fn = std::get_if<function_declaration>(&syntax)) {
                        if (const auto id = source.symbol_for({ i })) {
                            for (auto param : std::get<function_symbol>(context[*id].value).parameters) scopes[param.index] = i;
                        }
                    } else if (const auto* selection = std::get_if<match_statement>(&syntax)) {
                        if (selection->subject) local(*selection->subject, i);
                        for (const auto& arm : selection->arms) {
                            for (auto field : arm.bindings) local(field, arm.body.index);
                            local(arm.body, arm.body.index);
                        }
                        if (selection->fallback) local(*selection->fallback, selection->fallback->index);
                    } else if (const auto* attempt = std::get_if<try_expression>(&syntax)) {
                        // Handler locals are introduced before the guard, outside
                        // the body's statement list. Their lifetime ends with this arm.
                        for (const auto& handler : attempt->handlers) {
                            if (handler.binding) local(*handler.binding, handler.body.index);
                            if (handler.saved) local(*handler.saved, handler.body.index);
                        }
                    } else if (const auto* loop = std::get_if<for_statement>(&syntax)) {
                        local(loop->initializer, i);
                        local(loop->body, i);
                    } else if (const auto* op = std::get_if<unary_expression>(&syntax); op && op->operation == ampersand) {
                        auto operand = op->operand;
                        while (const auto* group = std::get_if<parenthesized_expression>(&tree[operand].value))
                            operand = group->expression;
                        if (std::holds_alternative<name_expression>(tree[operand].value) ||
                            std::holds_alternative<qualified_name_expression>(tree[operand].value))
                            if (auto id = source.symbol_for(operand)) exposed.insert(id->index);
                    }
                }
                for (key i = 0; i < source.symbols.size(); ++i) {
                    const auto* var = std::get_if<variable_symbol>(&source.symbols[i].value);
                    if (var && !scopes.contains(i) && (!var->read_only || (var->type && context.declarations.has_mutable_fields(*var->type))))
                        exposed.insert(i);
                }
                ready = true;
                return *this;
            }
        };

        // Without a graph, only bound constant initializers can need a
        // memory check. Plain integer literals cannot introduce obligations
        // unless the destination carries a scalar constraint.
        bool needs_initializer_check(const compilation_unit_result& file, const symbol& item) {
            const auto* variable = std::get_if<variable_symbol>(&item.value);
            if (!variable) return false;
            const auto& tree = file.syntax.tree;
            if (variable->declaration.index >= tree.nodes.size()) return true;
            const auto* decl = std::get_if<variable_declaration>(&tree[variable->declaration].value);
            if (!decl || !decl->requires_constant) return false;
            const auto* expr = file.expression_for(decl->initializer);
            if (!expr) return false;
            if (item.scalar || !variable->type || !is_integer(*variable->type) || !is_integer(expr->type)) return true;
            auto input = decl->initializer;
            if (const auto* unary = std::get_if<unary_expression>(&tree[input].value)) {
                if (unary->operation != minus || !expr->operation || !is_integer(expr->operation->operand_type)) return true;
                input = unary->operand;
            }
            return !std::holds_alternative<literal_expression>(tree[input].value);
        }

        bool needs_precision_proof(const bound_expression& value) {
            return (value.conversion == implicit_conversion::integer_to_float || value.conversion == implicit_conversion::integer_to_double) &&
                !conversion_to(value.type, value.converted_type());
        }

        bool exactly_representable(const fact& value, type_symbol format) {
            const auto digits = format == type_symbol::single ? 24u : 53u;
            const number_type limit = number_type(1) << digits;
            if (contains({ -limit, limit }, value.range)) return true;
            // Outside the consecutive range, e.g. 2^24 + 2, the low zero
            // bits do not consume significand bits. Check every alternative.
            auto exact = [&](number_type n) {
                if (n < 0) n = -n;
                return n <= limit || boost::multiprecision::msb(n) - boost::multiprecision::lsb(n) < digits;
            };
            if (value.range.lo == value.range.hi) return exact(value.range.lo);
            return value.constants && std::ranges::all_of(*value.constants, [&](decimal_bound n) { return exact(bound_value(n)); });
        }

        struct flow_observations {
            std::unordered_map<key, integer_flow> integers;
            std::map<key, interval> callback_inputs;
            std::vector<binding_diagnostic> warnings;
        };

        // Each batch sees one immutable set of contracts. Publication still
        // follows the original queue, including its recursion budget.
        // Replay if an input changed or a proof consulted the wider program.
        struct inference_trial {
            inferred_contracts result;
            std::vector<const inferred_contracts*> inputs;
            bool requires_replay = false;

            void observe(const inferred_contracts& input) {
                if (requires_replay || (!inputs.empty() && inputs.back() == &input)) return;
                if (inputs.size() == 32) requires_replay = true;
                else if (!std::ranges::contains(inputs, &input)) inputs.push_back(&input);
            }

            bool current(const std::unordered_set<const inferred_contracts*>& published) const {
                return !requires_replay && std::ranges::none_of(inputs, [&](auto input) { return published.contains(input); });
            }
        };

        // A member's subtree is contiguous in postorder. A template copy
        // keeps its original byte offsets, which can overlap earlier copies.
        std::optional<key> first_member_node(const syntax_tree& tree, node_id owner) {
            const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
            const auto member = std::ranges::lower_bound(members, owner.index, {}, &node_id::index);
            if (member == members.end() || member->index != owner.index) return {};
            return member == members.begin() ? 0 : (member - 1)->index + 1;
        }

        class memory_checker {
            const compilation_context& context;
            std::span<std::optional<file_layout>> layouts;
            const file_layout& layout;
            global_variables globals;
            destructor_index destructors{ context };
            compilation_unit_result& source;
            std::vector<binding_diagnostic>& diagnostics;
            function_body file;
            const syntax_tree& tree;
            const language_pack& language;
            std::unordered_set<key> reported;
            unsigned proof_attempts = 0;
            std::set<std::pair<key, key>> resource_warnings;
            bool diagnosing = false;
            bool planning_checks = false;
            std::optional<symbol_id> current_function;
            std::optional<proof::sum_loop> sum_loop;
            std::vector<fact> entry_arguments;
            std::vector<fact> filtered_entries;
            inferred_contracts* collecting = nullptr;
            inference_trial* trial = nullptr;

            const inferred_contracts& contracts_of(const function_symbol& fn) const {
                if (trial) trial->observe(fn.inferred);
                return fn.inferred;
            }

            flow_observations* observations = nullptr;
            evaluation_result* checks = nullptr;
            return_facts exits;

            // Only ranges cross the call boundary. Origins and addresses use
            // symbol indices local to the caller and cannot be copied.
            struct call_bounds {
                std::vector<interval> arguments;
                std::optional<interval> result;
            };
            std::unordered_map<key, call_bounds> calls;
            std::span<const interval> supplied;

            bool integer_parameter(const fact& value) const {
                if (value.origin == none) return false;
                const auto type = symbol_type(value.origin);
                return is_integer(type) && integer_width(type) <= 64;
            }

            key position(const fact& value) const {
                if (value.origin == none) return none;
                auto it = std::ranges::find(entry_arguments, value.origin, &fact::origin);
                return it == entry_arguments.end() ? none : key(it - entry_arguments.begin());
            }

            std::optional<contract_operand> entry_operand(const fact& value) const {
                if (integer_parameter(value)) {
                    if (const auto i = position(value); i != none) return i;
                }
                if (value.range.lo == value.range.hi && contains({ -number_type(UINT64_MAX), UINT64_MAX }, value.range))
                    return literal(value.range.lo);
                return {};
            }

            std::optional<contract_guard> path_guard(const state& values) const {
                for (key i = 0; i < entry_arguments.size(); ++i) {
                    const auto id = entry_arguments[i].origin;
                    if (id == none || symbol_type(id) != type_symbol::boolean) continue;
                    const auto flag = get(values, id);
                    if (flag.origin == id && flag.range.lo == flag.range.hi)
                        return contract_guard{ i, flag.range.lo != 0 };
                }
                return {};
            }

            bool require(const state& values, node_id where, const fact& left, token_kind op, const fact& right,
                         std::optional<contract_guard> guard = {}, proof::obligation goal = {}) {
                if (!diagnosing || proves(left, op, right)) return true;
                if (!current_function) return false;
                const auto& declared = context.function_syntax(*current_function).contracts;
                // Suggestions never discharge an obligation. Without a written
                // constraint the operation itself decides whether proof is mandatory.
                if (declared.accepts_all || (!collecting && !declared.constrains_inputs())) return false;
                const auto a = entry_operand(left);
                const auto b = entry_operand(right);
                if (!a || !b || *a == *b || (std::holds_alternative<decimal_bound>(*a) && std::holds_alternative<decimal_bound>(*b)))
                    return false;
                comparison_contract test{ false, *a, op, *b, tree[where].span, guard ? guard : path_guard(values) };
                if (collecting) {
                    if (goal.kind != proof::check::none && supplied.empty() && proof_attempts < 12) {
                        ++proof_attempts;
                        if (trial) trial->requires_replay = true;
                        if (proof::implied(context, *current_function, where, goal)) return true;
                    }
                    if (!std::ranges::contains(collecting->missing, test)) collecting->missing.push_back(test);
                } else if (auto* issue = contract_error(where, msg::missing_precondition, describe_contract(context, *current_function, test), goal))
                    issue->detail = binding_diagnostic::input_requirement{where, describe_condition(context, *current_function, test)};
                return true;
            }

            interval limits(const symbol& item, type_symbol type) const {
                return item.scalar ? bounds(context.declarations.scalars[*item.scalar]) : domain(type);
            }

            binding_diagnostic* report_failure(node_id node, std::string message, proof::obligation goal, type_symbol numeric_cast = type_symbol::error) {
                if (reported.contains(node.index)) return nullptr;
                binding_diagnostic diagnostic{ tree[node].span, std::move(message) };
                diagnostic.numeric_cast = numeric_cast;
                if (current_function && goal.kind != proof::check::none && proof_attempts < 12) {
                    ++proof_attempts;
                    if (trial) trial->requires_replay = true;
                    if (proof::verify(context, *current_function, node, goal, diagnostic)) return nullptr;
                }
                reported.insert(node.index);
                diagnostics.push_back(std::move(diagnostic));
                return &diagnostics.back();
            }

            binding_diagnostic* contract_error(node_id node, message_id<1> message, std::string_view name, proof::obligation goal = {}) {
                if (!diagnosing || collecting) return nullptr;
                return report_failure(node, language(message, name), goal);
            }

            bool integer_literal(node_id input) const {
                const auto& syntax = tree[input].value;
                const auto* sign = std::get_if<unary_expression>(&syntax);
                return std::holds_alternative<literal_expression>(syntax) || (sign && sign->operation == minus &&
                    std::holds_alternative<literal_expression>(tree[sign->operand].value));
            }

            // Keep boundary values first. A candidate must fit the original
            // integer type and satisfy the comparison that failed.
            static std::vector<decimal_bound> matching_integers(type_symbol type, token_kind op, const fact& other) {
                if (!is_integer(type) || integer_width(type) > 64 || other.range.lo != other.range.hi) return {};
                const auto limit = other.range.lo;
                const auto range = domain(type);
                std::vector<decimal_bound> choices;
                for (number_type value : {limit, number_type(limit + 1), number_type(limit - 1), number_type(0), number_type(1), number_type(2)}) {
                    if (value < range.lo || value > range.hi || !proves(constant(value), op, other)) continue;
                    const auto number = literal(value);
                    if (!std::ranges::contains(choices, number)) choices.push_back(number);
                    if (choices.size() == 3) break;
                }
                return choices;
            }

            void literal_choices(binding_diagnostic& issue, node_id input, token_kind op, const fact& other) const {
                if (!integer_literal(input) || !file.expression_for(input)) return;
                auto choices = matching_integers(type(input), op, other);
                if (!choices.empty()) issue.detail = binding_diagnostic::integer_choices{{input, std::move(choices)}};
            }

            void suggest_call_requirement(binding_diagnostic& issue, node_id node, const call_expression& call, const function_symbol& signature, std::span<const fact> inputs, std::span<const comparison_contract> conditions, const comparison_contract& condition, std::optional<contract_guard> guard) const {
                const auto left = operand(condition.left, inputs, {});
                const auto right = operand(condition.right, inputs, {});
                const auto inverse = negated(condition.operation);
                const bool checkable = !condition.safety && (!inverse || !proves(left, *inverse, right)) &&
                    !std::holds_alternative<contract_call>(condition.left) && !std::holds_alternative<contract_call>(condition.right);
                const auto a = entry_operand(left);
                const auto b = entry_operand(right);
                if (current_function && a && b && *a != *b && (!condition.guard || guard) &&
                    (std::holds_alternative<key>(*a) || std::holds_alternative<key>(*b))) {
                    const comparison_contract test{false, *a, condition.operation, *b, tree[node].span, guard};
                    issue.detail = binding_diagnostic::input_requirement{node, describe_condition(context, *current_function, test), {}, {}, checkable};
                    return;
                }
                // A relation between two arguments can be repaired at either
                // one. Preserve the other requirements on the changed input.
                binding_diagnostic::integer_choices choices;
                auto suggest = [&](const contract_operand& term, token_kind op, const fact& other) {
                    const auto* slot = std::get_if<key>(&term);
                    if (!slot || *slot >= call.arguments.size() || *slot >= signature.parameters.size() || call.uses_default(*slot)) return;
                    const auto input = call.arguments[*slot];
                    if (!file.expression_for(input) || !is_integer(type(input)) || other.range.lo != other.range.hi) return;
                    if (!integer_literal(input)) {
                        if (!current_function || condition.guard || name(input) == none || !choices.empty() ||
                            !std::holds_alternative<std::monostate>(issue.detail) || !contains(domain(type(input)), other.range)) return;
                        const auto id = source.binding_for(ungroup(input));
                        if (!id || id->file_index != source.scope.file_index || context[*id].scalar || context[*id].is_implicit_local()) return;
                        auto test = context[*id].name;
                        test += comparison_sign(op);
                        test += other.range.lo.str();
                        issue.detail = binding_diagnostic::input_requirement{node, std::move(test), id, {}, checkable};
                        return;
                    }
                    const auto& parameter = context[signature.parameters[*slot]];
                    const auto expected = std::get<parameter_symbol>(parameter.value).type;
                    const auto range = limits(parameter, expected);
                    auto numbers = matching_integers(type(input), op, other);
                    std::erase_if(numbers, [&](decimal_bound number) {
                        const auto replacement = constant(bound_value(number));
                        if (!contains(range, replacement.range)) return true;
                        auto substitute = [&](const contract_operand& value) {
                            return value == term ? replacement : operand(value, inputs, {});
                        };
                        return std::ranges::any_of(conditions, [&](const auto& test) {
                            if (test.postcondition || (test.left != term && test.right != term)) return false;
                            if (test.guard && test.guard->parameter < inputs.size()) {
                                const auto flag = inputs[test.guard->parameter].range;
                                if (flag.lo == flag.hi && (flag.lo != 0) != test.guard->when_true) return false;
                            }
                            return !proves(substitute(test.left), test.operation, substitute(test.right));
                        });
                    });
                    if (!numbers.empty()) choices.push_back({input, std::move(numbers), parameter.name});
                };
                suggest(condition.left, condition.operation, right);
                suggest(condition.right, reversed(condition.operation), left);
                if (!choices.empty()) issue.detail = std::move(choices);
            }

            void suggest_range(binding_diagnostic& issue, node_id where, const fact& value, interval range) const {
                if (!file.expression_for(where) || !is_integer(type(where)) || integer_width(type(where)) > 64) return;
                const auto original = domain(type(where));
                range.lo = std::max(range.lo, original.lo);
                range.hi = std::min(range.hi, original.hi);
                if (range.hi < range.lo) return;
                if (integer_literal(where)) {
                    binding_diagnostic::integer_operand choices{where, {literal(range.lo)}};
                    if (range.hi != range.lo) choices.values.push_back(literal(range.hi));
                    issue.detail = binding_diagnostic::integer_choices{std::move(choices)};
                    return;
                }
                if (!current_function || value.range.hi < range.lo || value.range.lo > range.hi) return;
                const auto parameter = position(value);
                std::optional<symbol_id> local;
                if (parameter == none) {
                    if (name(where) == none) return;
                    local = source.binding_for(ungroup(where));
                    if (!local || local->file_index != source.scope.file_index) return;
                }
                const auto origin = local ? local->index : value.origin;
                if (origin >= source.symbols.size() || source.symbols[origin].is_implicit_local() ||
                    source.symbols[origin].scalar || !is_integer(symbol_type(origin))) return;
                const auto& spelling = source.symbols[origin].name;
                std::string condition;
                if (value.range.lo < range.lo) condition = spelling + " >= " + range.lo.str();
                if (value.range.hi > range.hi) {
                    if (!condition.empty()) condition += " && ";
                    condition += spelling + " <= " + range.hi.str();
                }
                if (condition.empty()) return;
                issue.detail = binding_diagnostic::input_requirement{where, std::move(condition), local, {}, true};
            }

            // Plan before exception inference. The final proof pass may see
            // tighter facts, but must never silently drop an unplanned check.
            bool checked(node_id node, runtime_check test) {
                if (planning_checks) {
                    auto& tests = source.runtime_checks[node.index];
                    if (!std::ranges::contains(tests, test)) tests.push_back(std::move(test));
                    return true;
                }
                return std::ranges::contains(source.checks_for(node), test);
            }

            node_id checked_value(node_id node) const {
                if (const auto* attempt = std::get_if<try_expression>(&tree[node].value);
                    attempt && (attempt->kind == try_kind::forced || attempt->kind == try_kind::optional)) return attempt->body;
                return node;
            }

            void check_range(const symbol& target, const fact& value, node_id where, bool checked_call = false) {
                if (!target.scalar) return;
                const auto& scalar = context.declarations.scalars[*target.scalar];
                const auto range = bounds(scalar);
                if (contains(range, value.range)) return;
                const auto input = checked_value(where);
                if (diagnosing && !collecting && (checked_call || tree[input].checked_prefix) &&
                    !scalar.distinct() && value.range.hi >= range.lo && value.range.lo <= range.hi &&
                    file.expression_for(input) && is_integer(type(input)) && integer_width(type(input)) <= 64) {
                    if (planning_checks && current_function && proof::implied(context, *current_function, where, {proof::check::range, nullptr, &scalar})) return;
                    const bool lower = value.range.lo >= range.lo || checked(input, {result_operand{}, greater_equals, literal(range.lo), {}, check_failure});
                    const bool upper = value.range.hi <= range.hi || checked(input, {result_operand{}, less_equals, literal(range.hi), {}, check_failure});
                    if (lower && upper) return;
                }
                auto* issue = contract_error(where, msg::unproven_range, scalar.name, { proof::check::range, nullptr, &scalar });
                if (issue && is_integer(scalar.base) && integer_width(scalar.base) <= 64) suggest_range(*issue, where, value, range);
            }

            std::vector<comparison_contract> declared_conditions(symbol_id id) const {
                const auto& contract = context.function_syntax(id).contracts;
                const auto& parents = std::get<function_symbol>(context[id].value).overrides;
                auto result = contract.conditions;
                // Each inherited caller may use the override. With several
                // parents, only shared requirements may be assumed on entry.
                bool first = true;
                for (auto parent : parents) {
                    const auto inherited = declared_conditions(parent);
                    if (!first && !contract.constrains_inputs() && !contract.accepts_all) {
                        std::erase_if(result, [&](const auto& test) {
                            return !test.postcondition && !std::ranges::contains(inherited, test);
                        });
                    }
                    for (const auto& test : inherited) {
                        if (!test.postcondition && (!first || contract.constrains_inputs() || contract.accepts_all)) continue;
                        if (std::holds_alternative<contract_call>(test.left) || std::holds_alternative<contract_call>(test.right)) continue;
                        if (!std::ranges::contains(result, test)) result.push_back(test);
                    }
                    first = false;
                }
                return result;
            }

            std::vector<comparison_contract> conditions_for(symbol_id id) const {
                auto result = declared_conditions(id);
                const auto& inferred = contracts_of(std::get<function_symbol>(context[id].value)).conditions;
                result.insert(result.end(), inferred.begin(), inferred.end());
                return result;
            }

            std::vector<comparison_contract> assumptions;

            static bool view_pack_argument(const function_declaration& fn, std::size_t index) {
                if (fn.parameters.empty()) return false;
                const auto& parameter = fn.parameters[std::min(index, fn.parameters.size() - 1)];
                return parameter.view_pack;
            }

            // A generated class field initializer stores its argument directly.
            // Check the lifetime at construction, just as for an aggregate,
            // where the argument still distinguishes owned storage from a non-owning reference.
            static bool stored_class_argument(const function_declaration& declaration, const function_symbol& signature, std::size_t index) {
                return declaration.constructor != constructor_kind::none && is_class_type(signature.return_type) &&
                    index < declaration.parameters.size() && declaration.parameters[index].primary_field.has_value();
            }

            void enter(state& values, node_id owner) {
                current_function = file.symbol_for(owner);
                sum_loop = current_function ? proof::summation(context, *current_function) : std::nullopt;
                entry_arguments.clear();
                filtered_entries.clear();
                assumptions.clear();
                if (!current_function) return;
                const auto& fn = std::get<function_symbol>(context[*current_function].value);
                // Only audited safety requirements can narrow a subsequent
                // inference pass. Suggested ordinary preconditions never do.
                const auto& declaration = context.function_syntax(*current_function);
                const auto& declared = declaration.contracts;
                assumptions = collecting ? declared_conditions(*current_function) : conditions_for(*current_function);
                if (collecting)
                    for (const auto& test : collecting->conditions)
                        if (test.safety) assumptions.push_back(test);
                entry_arguments.reserve(fn.parameters.size());
                for (auto id : fn.parameters) {
                    auto value = get(values, id.index);
                    const auto& param = std::get<parameter_symbol>(context[id].value);
                    // A record passed by reference may carry pointers into the caller's local storage.
                    // A copy of the record or one of its pointers cannot outlive the call.
                    if (detail::span_view(context.declarations, param.type)) {
                        if (!stored_class_argument(declaration, fn, entry_arguments.size())) value.ptr.lifetime = caller_span;
                        values[id.index] = value;
                    } else if ((is_pointer(param.type) && view_pack_argument(declaration, entry_arguments.size())) ||
                        (param.by_address() && is_struct_type(param.type) && context.declarations.contains_pointer(param.type)) ||
                        context.declarations.span_pointer(param.type) != type_symbol::error) {
                        value.ptr.lifetime = scope(id.index);
                        values[id.index] = value;
                    }
                    if ((is_integer(param.type) || param.type == type_symbol::boolean || sequence(param.type)) && param.borrow == borrow_kind::none)
                        value.origin = id.index;
                    // A class parameter carries the caller's object identity even when
                    // the callee may modify the object through a mut handle.
                    if ((param.borrow == borrow_kind::none && (is_enum_type(param.type) || is_pointer(param.type))) ||
                        (is_class_type(param.type) && !param.reference)) value.resource = id.index;
                    if (!supplied.empty() && value.origin != none)
                        restrict_value(value, double_equals, fact{ supplied[entry_arguments.size()] });
                    entry_arguments.push_back(std::move(value));
                }
                if (diagnosing && !collecting && declared.constrains_inputs()) {
                    for (auto parent : fn.overrides) {
                        const auto inherited = declared_conditions(parent);
                        auto permitted = entry_arguments;
                        for (const auto& pre : inherited) {
                            if (pre.postcondition || pre.guard) continue;
                            if (const auto* i = std::get_if<key>(&pre.left))
                                restrict_value(permitted[*i], pre.operation, operand(pre.right, permitted, {}));
                            if (const auto* i = std::get_if<key>(&pre.right))
                                restrict_value(permitted[*i], reversed(pre.operation), operand(pre.left, permitted, {}));
                        }
                        for (const auto& pre : declared.conditions) {
                            if (pre.postcondition || std::ranges::contains(inherited, pre)) continue;
                            if (!proves(operand(pre.left, permitted, {}), pre.operation, operand(pre.right, permitted, {})))
                                contract_error(owner, msg::invalid_override_contract, context[parent].name);
                        }
                    }
                }
                for (const auto& test : assumptions) {
                    if (test.postcondition || test.guard) continue;
                    auto apply = [&](const contract_operand& left, token_kind op, const contract_operand& right) {
                        if (const auto* i = std::get_if<key>(&left))
                            restrict_value(entry_arguments[*i], op, operand(right, entry_arguments, {}));
                    };
                    apply(test.left, test.operation, test.right);
                    apply(test.right, reversed(test.operation), test.left);
                }
                for (const auto& clause : declared.ownership)
                    if (clause.effect == ownership_effect::require || clause.effect == ownership_effect::unsafe_require)
                        entry_arguments[clause.parameter].access = ownership::held;
                const auto& inferred = collecting ? collecting->owned_parameters : contracts_of(fn).owned_parameters;
                for (const auto i : inferred) entry_arguments[i].access = ownership::held;
                for (const auto& requirement : declared.memory) {
                    if (requirement.other) continue;
                    auto& p = entry_arguments[requirement.pointer].ptr;
                    const auto* n = std::get_if<decimal_bound>(&requirement.extent);
                    if (requirement.access == instruction_kind::aligned) {
                        if (n) p.alignment = std::max(p.alignment, n->magnitude);
                        continue;
                    }
                    if (!p.bounded) p.readable = p.writable = false;
                    p.bounded = true;
                    p.readable |= requirement.access == instruction_kind::readable;
                    p.writable |= requirement.access == instruction_kind::writable;
                    const auto base = fn.parameters[requirement.pointer];
                    if (!std::get<parameter_symbol>(context[base].value).by_address()) p.origin = { evaluation_result::pointer_origin::kind::parameter, base.index };
                    if (n) p.length = n->magnitude;
                    else p.count = fn.parameters[std::get<key>(requirement.extent)].index;
                }
                for (key i = 0; i < fn.parameters.size(); ++i)
                    if (entry_arguments[i].origin != none || entry_arguments[i].resource != none)
                        values[fn.parameters[i].index] = entry_arguments[i];
                if (collecting && std::ranges::any_of(entry_arguments, [&](const auto& item) { return item.origin != none && !integer_parameter(item); })) {
                    filtered_entries = entry_arguments;
                    for (auto& item : filtered_entries) if (!integer_parameter(item)) item.origin = none;
                }
            }

            // Most signatures have no non-integer origins to filter. In that
            // case all exits can read the original parameter facts directly.
            std::span<const fact> integer_entries() const {
                return filtered_entries.empty() ? entry_arguments : filtered_entries;
            }

            void check_unreleased(const state& values, node_id where, key returned, bool normal) {
                if (!current_function || !diagnosing || collecting) return;
                const auto& fn = std::get<function_symbol>(context[*current_function].value);
                const auto& clauses = context.function_syntax(*current_function).contracts.ownership;
                for (const auto& [id, value] : values) {
                    if (value.acquired_at == none || value.access == ownership::unknown || value.access == ownership::released) continue;
                    if (normal && value.resource != none && (returned == value.resource || std::ranges::any_of(clauses, [&](const auto& clause) {
                        return clause.effect == ownership_effect::acquire && clause.parameter < fn.parameters.size() &&
                               fn.parameters[clause.parameter].index == value.resource;
                    }))) continue;
                    if (!resource_warnings.emplace(where.index, value.acquired_at).second) continue;
                    const auto origin = value.resource == none ? id : value.resource;
                    const auto span = where.index == fn.declaration.index ? context[*current_function].name_span : tree[where].span;
                    binding_diagnostic warning{ span, language(msg::ownership_unbalanced, source.symbols[origin].name),
                                                diagnostic_severity::warning };
                    warning.notes.push_back({ tree.nodes[value.acquired_at].span, language(msg::ownership_obtained) });
                    warning.detail = binding_diagnostic::unreleased_access{*current_function, {current_function->file_index, origin}, where, normal};
                    diagnostics.push_back(std::move(warning));
                }
            }

            void suggest_return(binding_diagnostic& issue, node_id where, const fact& result, const comparison_contract& failed, std::span<const comparison_contract> conditions) const {
                if (failed.guard || failed.when_result_true || !file.expression_for(where)) return;
                const auto& symbol = context[*current_function];
                const auto type = std::get<function_symbol>(symbol.value).return_type;
                if (!is_integer(type) || integer_width(type) > 64 || symbol.scalar) return;
                const bool left = std::holds_alternative<result_operand>(failed.left);
                if (left == std::holds_alternative<result_operand>(failed.right)) return;
                const auto& limit = left ? failed.right : failed.left;
                const auto op = left ? failed.operation : reversed(failed.operation);
                auto choices = matching_integers(type, op, operand(limit, entry_arguments, result));
                std::erase_if(choices, [&](decimal_bound number) {
                    const auto candidate = constant(bound_value(number));
                    return std::ranges::any_of(conditions, [&](const auto& test) {
                        return test.postcondition && !proves(operand(test.left, entry_arguments, candidate), test.operation,
                                                            operand(test.right, entry_arguments, candidate));
                    });
                });
                if (integer_literal(where) && !choices.empty()) {
                    issue.detail = binding_diagnostic::integer_choices{{where, std::move(choices)}};
                    return;
                }
                const auto parameter = position(result);
                if (parameter == none || !integer_parameter(result) || std::holds_alternative<contract_call>(limit)) return;
                const comparison_contract required{false, parameter, op, limit};
                if (required.left == required.right) return;
                issue.detail = binding_diagnostic::input_requirement{where, describe_condition(context, *current_function, required), {}, std::move(choices)};
            }

            void check_return(const state& values, node_id where, const fact& result) {
                if (!current_function) return;
                check_unreleased(values, where, result.resource, true);
                const auto& item = context[*current_function];
                if (collecting && diagnosing) {
                    const auto type = std::get<function_symbol>(item.value).return_type;
                    if (type == type_symbol::boolean && result.range.hi != 0) {
                        auto success = values;
                        if (file.expression_for(where)) refine(success, where, true);
                        const auto entries = integer_entries();
                        std::vector<fact> inputs(entries.begin(), entries.end());
                        for (auto& value : inputs) {
                            if (value.origin == none) continue;
                            auto refined = get(success, value.origin);
                            if (refined.origin == value.origin) value = refined;
                        }
                        exits.observe_true(std::move(inputs));
                    } else if (sequence(type)) {
                        auto inputs = entry_arguments;
                        for (auto& input : inputs) {
                            if (input.origin == none) continue;
                            if (!sequence(symbol_type(input.origin))) {
                                input.origin = none;
                                continue;
                            }
                            const auto current = get(values, input.origin);
                            if (current.origin == input.origin) input = current;
                        }
                        exits.observe_length(result, inputs);
                    } else if (is_integer(type) && integer_width(type) <= 64) {
                        exits.observe(result, integer_entries());
                    }
                }
                check_range(item, result, where);
                const auto& signature = std::get<function_symbol>(item.value);
                const auto& clauses = context.function_syntax(*current_function).contracts.ownership;
                for (key i = 0; i < entry_arguments.size(); ++i) {
                    auto expected = entry_arguments[i].access;
                    for (const auto& clause : clauses) {
                        if (clause.parameter != i) continue;
                        if (clause.effect == ownership_effect::acquire) expected = ownership::held;
                        if (clause.effect == ownership_effect::release) expected = ownership::released;
                    }
                    if (expected == ownership::unknown) continue;
                    const auto id = signature.parameters[i].index;
                    const auto value = get(values, id);
                    if (value.resource != id || value.access != expected) error(where, msg::ownership_exit);
                }
                const auto conditions = declared_conditions(*current_function);
                for (const auto& test : conditions) {
                    if (!test.postcondition || proves(operand(test.left, entry_arguments, result), test.operation,
                                                     operand(test.right, entry_arguments, result))) continue;
                    auto* issue = contract_error(where, msg::postcondition_failed, proof::function_name(context, *current_function), { proof::check::postcondition, &test });
                    if (issue) suggest_return(*issue, where, result, test, conditions);
                }
            }

            // An exception can leave an expression before its final assignment.
            // Keep the state at the throwing calls separately from normal exit.
            std::optional<state> exceptional;

            struct graph_frame {
                const control_flow_graph& graph;
                graph_frame* outer;
                type_symbol type;
                std::vector<std::optional<state>> entries;
                std::vector<bool> visited;
                std::deque<key> pending;
                std::optional<fact> result;
                std::optional<state> failures;
                bool solving = true;

                graph_frame(const control_flow_graph& graph, graph_frame* outer, type_symbol type, state initial)
                    : graph(graph), outer(outer), type(type), entries(graph.blocks.size()), visited(graph.blocks.size()), pending{ graph.entry.index } {
                    entries[graph.entry.index] = std::move(initial);
                }
            };
            graph_frame* frame = nullptr;

            struct chain_paths {
                std::optional<state> skipped;
                bool active = true;
            };
            chain_paths* chain = nullptr;

            void record_exception(const state& values) {
                if (chain && !chain->active) return;
                if (exceptional) join(*exceptional, values, false);
                else exceptional = values;
            }

            const bound_expression& bound(node_id node) const { return *file.expression_for(node); }
            type_symbol type(node_id node) const { return bound(node).type; }
            type_symbol symbol_type(key id) const {
                const auto& symbol = source.symbols[id].value;
                if (const auto* param = std::get_if<parameter_symbol>(&symbol)) return param->type;
                return *std::get<variable_symbol>(symbol).type;
            }

            key scope(key id) const {
                const auto it = layout.scopes.find(id);
                return it == layout.scopes.end() ? none : it->second;
            }

            bool has_storage_root(key id) const {
                if (id == none) return false;
                if (layout.scopes.contains(id)) return true;
                // A file-scope binding has no enclosing block. Only runtime
                // declarations have a slot that a reference can designate.
                if (id >= source.symbols.size() || !globals.contains(source, id)) return false;
                const auto& variable = std::get<variable_symbol>(source.symbols[id].value);
                return !std::get<variable_declaration>(tree[variable.declaration].value).requires_constant;
            }

            node_id ungroup(node_id node) const {
                while (const auto* group = std::get_if<parenthesized_expression>(&tree[node].value)) node = group->expression;
                return node;
            }

            bool from_reference(node_id node) const {
                for (;;) {
                    node = ungroup(tree.argument_source(node));
                    const auto* value = file.expression_for(node);
                    if (!value) return false;
                    if (value->reference_result) return true;
                    if (const auto* item = std::get_if<subscript_expression>(&tree[node].value)) {
                        const auto container = type(item->array);
                        // A checked subscript designates an element even if
                        // the backing allocation has no named local root.
                        if (is_array_type(container) || context.declarations.span_pointer(container) != type_symbol::error) return true;
                        if (is_fixed_array(container)) {
                            node = item->array;
                            continue;
                        }
                    }
                    // A managed object has no unique local root. Its field
                    // is still addressable while the receiver is held alive.
                    if (value->operation && value->operation->operation == dot && is_class_type(value->operation->operand_type)) return true;
                    if (const auto id = name(node); id != none && borrowed_field(id) && scope(id) != none) return true;
                    const auto* op = std::get_if<unary_expression>(&tree[node].value);
                    if (!op || (op->operation != dot && op->operation != unwrap && op->operation != safe_unwrap)) return false;
                    node = op->operand;
                }
            }

            key name(node_id node) const {
                node = ungroup(node);
                if (!std::holds_alternative<name_expression>(tree[node].value)) return none;
                const auto id = file.symbol_for(node);
                return id ? id->index : none;
            }

            void error(node_id node, message_id<0> message, proof::obligation goal = {}) {
                if (diagnosing && !collecting) report_failure(node, language(message), goal);
            }

            fact initial_fact(key id) const {
                fact result;
                const auto t = symbol_type(id);
                result.range = limits(source.symbols[id], t);
                if (is_fixed_array(t)) result.ptr = { id, { 0, 0 }, fixed_length(t), none, scope(id), false, true };
                return result;
            }

            fact get(const state& values, key id) const {
                const auto found = values.find(id);
                if (found != values.end()) return found->second;
                return initial_fact(id);
            }

            void observe_integer(node_id node, source_span span, const fact& value, bool unreachable = false) const {
                if (!context.trace_evaluation) return;
                const auto id = file.symbol_for(node);
                if (!id || id->file_index != current_function->file_index || !layout.scopes.contains(id->index)) return;
                auto type = symbol_type(id->index);
                if (is_optional(type) && value.present == true) type = element_type(type);
                if (!is_integer(type) || integer_width(type) > 64) return;
                const auto base = limits(context[*id], type);
                const auto range = value.range;
                if (range.lo > range.hi || !contains(base, range)) return;

                auto record = [&](auto values) {
                    observations->integers.insert_or_assign(span.offset, integer_flow{ *id, std::move(values), unreachable });
                };
                if (value.constants) {
                    if (value.constants->empty()) return;
                    if (value.constants->size() == 1) record(value.constants->front());
                    else record(*value.constants);
                    return;
                }
                if (range.lo == range.hi) {
                    if (value.excluded != range.lo) record(literal(range.lo));
                    return;
                }
                integer_flow::bounds info;
                info.widened_from = value.widened_from;
                if (range.lo > base.lo) info.lower = literal(range.lo);
                if (range.hi < base.hi) info.upper = literal(range.hi);
                if (value.excluded && range.lo < *value.excluded && *value.excluded < range.hi)
                    info.excluded = literal(*value.excluded);
                if (info.lower || info.upper || info.excluded) record(info);
            }

            key sequence_name(node_id node) const {
                node = ungroup(node);
                while (const auto* op = std::get_if<unary_expression>(&tree[node].value)) {
                    if (op->operation != unwrap && op->operation != safe_unwrap) break;
                    node = ungroup(op->operand);
                }
                return name(node);
            }

            bool tracked_local(key id) const {
                if (!layout.scopes.contains(id) || layout.exposed.contains(id) || borrowed_storage(id)) return false;
                const auto* variable = std::get_if<variable_symbol>(&source.symbols[id].value);
                return !variable || !variable->alias();
            }

            key local_index(node_id node) const {
                node = ungroup(node);
                if (!std::holds_alternative<name_expression>(tree[node].value)) return none;
                const auto id = file.symbol_for(node);
                if (!id || id->file_index != source.scope.file_index || !tracked_local(id->index)) return none;
                return is_integer(symbol_type(id->index)) ? id->index : none;
            }

            std::optional<std::pair<key, std::uint64_t>> offset_index(node_id node) const {
                node = ungroup(node);
                const auto* sum = std::get_if<binary_expression>(&tree[node].value);
                if (!sum || sum->operation != plus || type(node) != usize_type) return {};
                const auto& op = bound(node).operation;
                if (!op || op->operand_type != usize_type || type(sum->left) != usize_type) return {};
                const auto index = local_index(sum->left);
                if (index == none) return {};
                const auto offset = constant_fact(bound(sum->right).constant, type(sum->right));
                if (!offset) return {};
                const auto amount = exact_size(offset->range);
                if (!amount) return {};
                return std::pair{ index, *amount };
            }

            // Only ordinary val fields on a stable local object have a repeatable length.
            std::optional<std::pair<key, sequence_path>> sequence_field(node_id node) const {
                node = ungroup(node);
                if (!is_text(type(node)) && !is_array_type(type(node))) return {};
                sequence_path path;
                while (const auto& op = bound(node).operation) {
                    if (op->operation != dot || !is_native_type(op->operand_type) || op->property || op->mapped_access || op->storage_path) return {};
                    const auto& record = context.declarations.native_definition(op->operand_type);
                    if (record.is_union || op->field_index >= record.access.size() || record.access[op->field_index] != field_access::val) return {};
                    path.emplace_back(op->operand_type, op->field_index);
                    const auto* field = std::get_if<unary_expression>(&tree[node].value);
                    if (!field) break;
                    node = ungroup(field->operand);
                }
                if (path.empty()) return {};
                const auto root = file.symbol_for(node);
                if (!root || root->file_index != source.scope.file_index || !tracked_local(root->index)) return {};
                const auto* variable = std::get_if<variable_symbol>(&source.symbols[root->index].value);
                if (variable && (!variable->read_only || variable->reassigned)) return {};
                std::ranges::reverse(path);
                return std::pair{ root->index, std::move(path) };
            }

            const field_bounds* bounds_for_field(const state& values, node_id node) const {
                const auto field = sequence_field(node);
                if (!field) return nullptr;
                const auto root = values.find(field->first);
                if (root == values.end()) return nullptr;
                const auto& fields = root->second.sequence_fields;
                const auto found = fields.find(field->second);
                return found == fields.end() ? nullptr : &found->second;
            }

            bool below_field_length(const state& values, const subscript_expression& item) const {
                const auto index = local_index(item.index);
                if (index == none) return false;
                const auto* field = bounds_for_field(values, item.array);
                return field && field->indices.contains(index);
            }

            std::optional<node_id> length_operand(node_id node) const {
                node = ungroup(node);
                const auto& syntax = tree[node].value;
                if (const auto* call = std::get_if<call_expression>(&syntax); call && call->arguments.size() == 1) {
                    if (call->instruction == instruction_kind::text_size) return call->arguments.front();
                    // The library's byte[].size() counts the same elements as .length,
                    // but returns usize. An unrelated extension can return any value.
                    if (call->method && type(node) == usize_type) {
                        const auto id = file.symbol_for(node);
                        if (id && context.module(id->file_index) == "$std" && detail::operation(context, *id, "storage_operation") == "array_length")
                            return call->arguments.front();
                    }
                }
                if (const auto* member = std::get_if<unary_expression>(&syntax); member && member->operation == dot) {
                    const auto& op = bound(node).operation;
                    if (op && op->operation == dot && is_array_type(op->operand_type) && !op->property) return member->operand;
                }
                return {};
            }

            key length_receiver(node_id node) const {
                if (const auto operand = length_operand(node)) return sequence_name(*operand);
                node = ungroup(node);
                if (std::holds_alternative<qualified_name_expression>(tree[node].value)) {
                    const auto id = file.symbol_for(node);
                    if (id && id->file_index == source.scope.file_index && type(node) == type_symbol::integer &&
                        is_array_type(optional_base(symbol_type(id->index)))) return id->index;
                }
                return none;
            }

            static fact length_of(const fact& value) {
                fact length{ value.range };
                length.origin = value.origin;
                length.relations = value.relations;
                return length;
            }

            static void constrain_length(fact& result, const fact& input, bool equal) {
                if (!equal) return constrain_upper(result, input, false);
                restrict_value(result, double_equals, input);
                result.origin = input.origin;
                result.relations = input.relations;
            }

            std::optional<fact> constant_fact(const constant_value& value, type_symbol type) const {
                if (const auto* pointer = std::get_if<static_address>(&value)) {
                    fact result;
                    result.ptr.null = !pointer->file;
                    result.ptr.nonnull = pointer->file.has_value();
                    result.ptr.bounded = true;
                    result.ptr.length = pointer->file ? 1 : 0;
                    result.ptr.cv = qualifiers(type);
                    if (pointer->file && &context.files[*pointer->file] == &source) result.ptr.root = pointer->symbol;
                    return result;
                }
                if (const auto* flag = std::get_if<bool>(&value)) return constant(*flag ? 1 : 0);
                if (const auto* n = std::get_if<std::int32_t>(&value)) return fact{ { *n, *n } };
                if (const auto* n = std::get_if<sized_integer>(&value); n && integer_width(n->type) <= 64) {
                    const number_type v(n->decimal);
                    return fact{ { v, v } };
                }
                if (const auto* text = std::get_if<constant_string>(&value)) {
                    if (is_pointer(type)) {
                        fact result;
                        result.ptr.nonnull = true;
                        result.ptr.bounded = true;
                        result.ptr.length = (*text)->size() / stride(pointee(type));
                        result.ptr.cv = qualifiers(type);
                        return result;
                    }
                    const auto length = (*text)->size() / stride(text_unit(type));
                    return sized_value({ length, length });
                }
                if (const auto* array = std::get_if<constant_array>(&value)) {
                    const auto& items = (*array)->elements;
                    if (is_optional(type)) {
                        fact result{ domain(element_type(type)) };
                        if (!items.empty()) result = constant_fact(items.front(), element_type(type)).value_or(result);
                        result.present = !items.empty();
                        return result;
                    }
                    if (is_array_type(type)) return sized_value({ items.size(), items.size() });
                }
                return {};
            }

            fact read(const state& values, node_id node) const {
                const auto& value = bound(node);
                if (is_fixed_array(value.type) && value.operation && value.operation->operation == dot) {
                    fact result;
                    result.ptr.bounded = true;
                    result.ptr.length = fixed_length(value.type);
                    return result;
                }
                if (auto known = constant_fact(value.constant, value.type)) return *known;
                if (const auto id = length_receiver(node); id != none) {
                    auto count = length_of(get(values, id));
                    count.range.hi = std::min(count.range.hi, domain(value.type).hi);
                    return count;
                }
                if (const auto id = name(node); id != none) {
                    auto value = get(values, id);
                    value.storage.reset();
                    return value;
                }
                fact result;
                result.range = domain(value.type);
                if (value.operation && value.operation->operation == dot && (is_array_type(value.type) || is_text(value.type))) {
                    if (const auto* bounds = bounds_for_field(values, node)) result.range.lo = bounds->minimum_length;
                }
                return result;
            }

            // A write also kills relational facts referring to the old value.
            void forget(state& values, key id) const {
                // Forgetting a pointer's target cannot turn a local address
                // into an address that is allowed to escape.
                const auto old = values.find(id);
                if (old != values.end() && old->second.ptr.lifetime != none) {
                    const auto lifetime = old->second.ptr.lifetime;
                    old->second = {};
                    old->second.ptr.lifetime = lifetime;
                } else values.erase(id);
                for (auto& [other, value] : values) {
                    if (value.resource == id) {
                        value.resource = none;
                        value.access = ownership::unknown;
                        value.acquired_at = none;
                        value.unavailable = {};
                    }
                    value.distances.erase(id);
                    for (auto& [path, field] : value.sequence_fields) field.indices.erase(id);
                    if (value.offset_bound && value.offset_bound->first == id) value.offset_bound.reset();
                    if (value.below == id) value.below = none;
                    if (value.ptr.count == id) value.ptr.count = none;
                    if (value.storage && value.storage->count == id) value.storage->count = none;
                    for (auto& [path, link] : value.links) if (link.count == id) link.count = none;
                }
            }

            void invalidate_aliases(state& values) const {
                for (auto id : layout.exposed) forget(values, id);
            }

            void apply_release(state& values, type_symbol type) {
                if (layout.exposed.empty()) return;
                for (auto id : destructors.lookup(type)) {
                    if (std::get<function_symbol>(context[id].value).inferred_pure) continue;
                    invalidate_aliases(values);
                    return;
                }
            }

            void apply_instruction_writes(state& values, node_id node, const assembly_expression& code) const {
                if (native_instructions(code.target)) {
                    if (code.bound_operands) {
                        const auto output = source.instruction_values.find({ node.index, 0 });
                        if (output != source.instruction_values.end()) forget(values, output->second.index);
                    } else {
                        // A raw sequence can store through an address and fall through.
                        invalidate_aliases(values);
                    }
                    return;
                }
                bool globals = false, arguments = false, locals = false;
                for (const auto& op : code.instructions) {
                    const auto& name = op.mnemonic;
                    if (name == "invokestatic" || name == "call" || name == "calli" || name == "jmp") globals = true;
                    const auto slot = referenced_slot(code.target, op);
                    if (!slot || !slot->written) continue;
                    const auto bound = source.instruction_slots.find({ node.index, op.span.offset });
                    if (bound != source.instruction_slots.end()) {
                        forget(values, bound->second.index);
                        continue;
                    }
                    // Numeric JVM slots include both arguments and locals.
                    // The exact numbering is assigned by the target later.
                    globals |= slot->storage == instruction_storage::global;
                    arguments |= slot->storage == instruction_storage::argument || slot->storage == instruction_storage::jvm_slot;
                    locals |= slot->storage == instruction_storage::local || slot->storage == instruction_storage::jvm_slot;
                }
                if (globals) invalidate_aliases(values);
                if (!arguments && !locals) return;
                for (const auto& [id, owner] : layout.scopes) {
                    const auto* var = std::get_if<variable_symbol>(&source.symbols[id].value);
                    if (var ? locals && !var->read_only : arguments) forget(values, id);
                }
            }

            bool can_increment(const fact& before, type_symbol type) const {
                const auto maximum = domain(type).hi;
                if (before.range.hi < maximum) return true;
                // Widening a loop merge can lose the numeric bound while
                // every predecessor still proves i < an entry parameter.
                return std::ranges::any_of(before.relations, [&](auto relation) {
                    return relation.first == less && domain(symbol_type(relation.second)).hi <= maximum;
                });
            }

            bool local_counter(key id) const {
                if (!layout.scopes.contains(id) || layout.exposed.contains(id)) return false;
                const auto* variable = std::get_if<variable_symbol>(&source.symbols[id].value);
                return variable && !variable->alias() && !variable->read_only && is_integer(symbol_type(id)) && integer_width(symbol_type(id)) <= 64;
            }

            // A filtered counter can lead its induction variable by one
            // between the update and the latch. Larger distances are dropped.
            static void record_distance(fact& value, key other, int distance) {
                if (distance <= 1 && value.distances.size() < 8)
                    value.distances.emplace(other, std::max(-1, distance));
            }

            // Updating x by one increases x-y and decreases y-x. Preserve
            // both directions across the invalidation of the old binding.
            void replace_counter(state& values, key id, fact& value, bool increment) const {
                value.distances.clear();
                const bool exact = value.range.lo == value.range.hi;
                if (!local_counter(id) || (!increment && !exact && value.origin == none)) return forget(values, id);
                if (increment) {
                    if (const auto it = values.find(id); it != values.end())
                        for (auto [peer, d] : it->second.distances) record_distance(value, peer, d + 1);
                }
                std::vector<std::pair<key, int>> incoming;
                for (const auto& [peer, prior] : values) {
                    if (peer == id) continue;
                    if (increment) {
                        if (auto it = prior.distances.find(id); it != prior.distances.end())
                            incoming.emplace_back(peer, it->second - 1);
                    } else if (local_counter(peer) && proves(value, double_equals, prior)) {
                        record_distance(value, peer, 0);
                        incoming.emplace_back(peer, 0);
                    }
                }
                forget(values, id);
                for (auto [peer, d] : incoming) record_distance(values.at(peer), id, d);
            }

            void assign(state& values, key id, fact value, node_id where, bool increment = false) {
                check_range(source.symbols[id], value, where);
                if (source.symbols[id].scalar && tree[checked_value(where)].checked_prefix) {
                    const auto valid = bounds(context.declarations.scalars[*source.symbols[id].scalar]);
                    value.range.lo = std::max(value.range.lo, valid.lo);
                    value.range.hi = std::min(value.range.hi, valid.hi);
                }
                if (value.ptr.lifetime < scope(id)) error(where, msg::address_escape);
                replace_counter(values, id, value, increment);
                const auto type = symbol_type(id);
                if (is_optional(type)) {
                    const auto& input = bound(where);
                    if (input.conversion == implicit_conversion::optional_wrap) value.present = true;
                    else if (const auto* items = std::get_if<constant_array>(&input.constant); items && is_optional(input.type))
                        value.present = !(*items)->elements.empty();
                } else value.present.reset();
                if (value.storage) {
                    const auto* variable = std::get_if<variable_symbol>(&source.symbols[id].value);
                    if (!variable || !variable->read_only || layout.exposed.contains(id) ||
                        type != bound(where).type || !std::holds_alternative<call_expression>(tree[ungroup(where)].value))
                        value.storage.reset();
                }
                if (value.resource == none && (is_enum_type(type) || is_pointer(type) || is_class_type(type)) &&
                    std::holds_alternative<variable_symbol>(source.symbols[id].value)) value.resource = id;
                if (value.below == id) value.below = none;
                value.offset_bound.reset();
                value.sequence_fields.clear();
                if (value.ptr.count == id) value.ptr.count = none;
                for (auto& [path, link] : value.links) if (link.count == id) link.count = none;
                values.insert_or_assign(id, std::move(value));
            }

            static void join_address(address& p, const address& q, bool widen) {
                const auto cv = p.cv | q.cv;
                const auto literal = p.literal_address == q.literal_address ? p.literal_address : std::nullopt;
                const auto element = p.storage_element == q.storage_element ? p.storage_element : type_symbol::void_type;
                const auto readable = p.readable && q.readable;
                const auto writable = p.writable && q.writable;
                const auto alignment = std::min(p.alignment, q.alignment);
                const auto nonnull = p.nonnull && q.nonnull;
                if (p.root != q.root || p.path != q.path || p.length != q.length || p.count != q.count || p.bounded != q.bounded ||
                    p.erased_stride != q.erased_stride || p.trailing_bytes != q.trailing_bytes) {
                    p = { none, {}, -1, none, std::min(p.lifetime, q.lifetime), p.null && q.null, p.bounded || q.bounded };
                } else {
                    merge(p.offset, q.offset, {}, widen);
                    p.lifetime = std::min(p.lifetime, q.lifetime);
                    p.null &= q.null;
                    p.inside &= q.inside;
                    p.rebased |= q.rebased;
                    p.shared_path |= q.shared_path;
                    if (p.origin != q.origin) p.origin.reset();
                }
                p.cv = cv;
                p.literal_address = literal;
                p.storage_element = element;
                p.readable = readable;
                p.writable = writable;
                p.alignment = alignment;
                p.nonnull = nonnull;
            }

            void join_fact(fact& value, const fact& incoming, interval bounds, bool widen) const {
                if (value.present != incoming.present) value.present.reset();
                join_constants(value.constants, value.range, incoming);
                if (value.widened_from != incoming.widened_from) value.widened_from = type_symbol::error;
                merge(value.range, incoming.range, bounds, widen);
                join_relations(value, incoming);
                join_origins(value, incoming);
                if (value.resource != incoming.resource) {
                    value.resource = none;
                    if (value.access == ownership::held) value.access = ownership::mixed;
                }
                if (value.access != incoming.access) value.access = ownership::mixed;
                value.acquired_at = std::min(value.acquired_at, incoming.acquired_at);
                for (key i = 0; i < value.unavailable.size(); ++i)
                    value.unavailable[i].merge(incoming.unavailable[i]);
                if (value.resource_status != incoming.resource_status) value.resource_status = none;
                if (!incoming.storage) value.storage.reset();
                else if (value.storage) value.storage->intersect(*incoming.storage);
                if (value.linear != incoming.linear) value.linear.reset();
                if (value.element_lengths && incoming.element_lengths) {
                    if (widen && value.element_lengths != incoming.element_lengths) value.element_lengths.reset();
                    else merge(*value.element_lengths, *incoming.element_lengths, {}, false);
                } else value.element_lengths.reset();
                if (value.excluded != incoming.excluded) value.excluded.reset();
                if (value.offset_bound != incoming.offset_bound) value.offset_bound.reset();
                for (auto it = value.sequence_fields.begin(); it != value.sequence_fields.end();) {
                    const auto other = incoming.sequence_fields.find(it->first);
                    if (other == incoming.sequence_fields.end()) it = value.sequence_fields.erase(it);
                    else {
                        it->second.intersect(other->second);
                        ++it;
                    }
                }
                if (value.below != incoming.below) value.below = none;
                if (value.span_extent != incoming.span_extent) value.span_extent = none;
                for (auto it = value.distances.begin(); it != value.distances.end();) {
                    const auto other = incoming.distances.find(it->first);
                    if (other == incoming.distances.end()) it = value.distances.erase(it);
                    else {
                        it->second = std::max(it->second, other->second);
                        ++it;
                    }
                }
                const auto unknown_lifetime = std::min(value.untracked_lifetime(), incoming.untracked_lifetime());
                for (auto& [path, link] : value.links) {
                    const auto it = incoming.links.find(path);
                    address unknown;
                    unknown.lifetime = incoming.ptr.lifetime;
                    join_address(link, it == incoming.links.end() ? unknown : it->second, widen);
                }
                for (const auto& [path, link] : incoming.links) {
                    if (value.links.contains(path)) continue;
                    auto& prior = value.links[path];
                    prior.lifetime = value.ptr.lifetime;
                    join_address(prior, link, widen);
                }
                if (!value.links.empty()) value.unknown_link_lifetime = unknown_lifetime;
                join_address(value.ptr, incoming.ptr, widen);
            }

            // Only facts shared by all predecessors survive. Widen growing
            // loop ranges at the header, then apply the test again on entry.
            void join(state& old, const state& next, bool widen, bool* changed = nullptr) const {
                for (const auto& [id, value] : next) {
                    if ((value.ptr.lifetime != none || value.ptr.bounded || !value.links.empty() ||
                         value.access != ownership::unknown || std::ranges::any_of(value.unavailable, [](const auto& event) { return event.call != none; })) &&
                        !old.contains(id)) old.emplace(id, initial_fact(id));
                }
                for (auto& [id, value] : old) {
                    const auto incoming = next.find(id);
                    // Identical facts are already at a fixed point. Preserve
                    // normalization of finite choices and relation lists.
                    if (incoming != next.end() && !value.constants && value.relations.empty() && value == incoming->second) continue;
                    // Only worklist joins need a change signal. Once any fact
                    // changed, merge the rest without snapshotting them.
                    std::optional<fact> before;
                    if (changed && !*changed) before.emplace(value);
                    const auto bounds = limits(source.symbols[id], symbol_type(id));
                    if (incoming != next.end())
                        join_fact(value, incoming->second, bounds, widen);
                    else join_fact(value, initial_fact(id), bounds, widen);
                    if (before && value != *before) *changed = true;
                }
            }

            bool propagate(state& entry, const state& incoming, bool widen) const {
                bool changed = false;
                join(entry, incoming, widen, &changed);
                return changed;
            }

            void refine_resource_status(state& values, node_id status, node_id zero) const {
                if (read(values, zero).range != interval{ 0, 0 }) return;
                const auto node = ungroup(status);
                const auto slot = name(node);
                const auto call = slot == none ? node.index : get(values, slot).resource_status;
                if (call == none) return;
                for (auto& [id, value] : values) {
                    for (auto& event : value.unavailable)
                        if (event.call == call) event.confirmed = true;
                }
            }

            void refine_pointer(state& values, key id, bool nonnull) const {
                if (id == none) return;
                auto value = get(values, id);
                value.ptr.null = !nonnull;
                value.ptr.nonnull = nonnull;
                values[id] = std::move(value);
            }

            void refine_field_length(state& values, node_id receiver, interval lengths, key below = none) const {
                if (lengths.lo > lengths.hi || (lengths.lo <= 0 && below == none)) return;
                const auto field = sequence_field(receiver);
                if (!field) return;
                auto root = values.find(field->first);
                if (root == values.end()) root = values.emplace(field->first, initial_fact(field->first)).first;
                auto& bounds = root->second.sequence_fields[field->second];
                if (lengths.lo > 0) bounds.minimum_length = std::max(bounds.minimum_length, static_cast<std::uint64_t>(lengths.lo));
                if (below == none) return;
                bounds.indices.insert(below);
                // A loop counter strictly below the greatest possible length can still advance by one.
                auto index = get(values, below);
                restrict_value(index, less, fact{ lengths });
                values[below] = std::move(index);
            }

            void refine(state& values, node_id condition, bool truth) const {
                condition = ungroup(condition);
                const auto& syntax = tree[condition].value;
                if (const auto* unary = std::get_if<unary_expression>(&syntax); unary && unary->operation == bang)
                    return refine(values, unary->operand, !truth);
                if (const auto id = name(condition); id != none && type(condition) == type_symbol::boolean) {
                    auto flag = get(values, id);
                    flag.range = constant(truth ? 1 : 0).range;
                    values[id] = flag;
                    const auto index = position(flag);
                    for (const auto& test : assumptions) {
                        if (!test.guard || test.guard->parameter != index || test.guard->when_true != truth) continue;
                        auto apply = [&](const contract_operand& left, token_kind op, const contract_operand& right) {
                            const auto* i = std::get_if<key>(&left);
                            if (!i) return;
                            const auto original = entry_arguments[*i].origin;
                            for (auto& [name, value] : values)
                                if (value.origin == original && original != none)
                                    restrict_value(value, op, operand(right, entry_arguments, {}));
                        };
                        apply(test.left, test.operation, test.right);
                        apply(test.right, reversed(test.operation), test.left);
                    }
                    return;
                }
                if (const auto* call = std::get_if<call_expression>(&syntax); call && !call->arguments.empty()) {
                    if (call->instruction == instruction_kind::text_empty) {
                        const auto receiver = call->arguments.front();
                        const auto id = sequence_name(receiver);
                        if (id == none) {
                            if (!truth) refine_field_length(values, receiver, { 1, domain(usize_type).hi });
                            return;
                        }
                        if (layout.exposed.contains(id)) return;
                        auto input = get(values, id);
                        restrict_value(input, truth ? double_equals : greater, constant(0));
                        values[id] = input;
                        return;
                    }
                    const auto target = file.symbol_for(condition);
                    if (!target) return;
                    const auto* fn = std::get_if<function_symbol>(&context[*target].value);
                    if (fn && fn->resource.action == resource_action::probe && !call->arguments.empty()) {
                        const auto receiver = name(call->arguments.front());
                        if (receiver == none) return;
                        const auto resource = get(values, receiver).resource;
                        if (resource == none) return;
                        for (auto& [id, value] : values) {
                            if (value.resource == resource)
                                value.unavailable[fn->resource.state] = truth ? resource_transition{} : resource_transition{ condition.index, true };
                        }
                        return;
                    }
                    if (!truth) return;
                    if (!fn || fn->parameters.size() != call->arguments.size()) return;
                    // A later argument may overwrite an earlier one. Only
                    // refine stable names in calls with simple arguments.
                    for (auto arg : call->arguments)
                        if (name(arg) == none && std::holds_alternative<std::monostate>(bound(arg).constant)) return;
                    for (const auto& test : contracts_of(*fn).conditions) {
                        if (!test.when_result_true) continue;
                        const auto index = std::get_if<key>(&test.left);
                        if (!index || !std::holds_alternative<decimal_bound>(test.right)) continue;
                        const auto id = name(call->arguments[*index]);
                        if (id == none || layout.exposed.contains(id)) continue;
                        auto value = get(values, id);
                        restrict_value(value, test.operation, operand(test.right, {}, {}));
                        values[id] = value;
                    }
                    return;
                }
                const auto* test = std::get_if<binary_expression>(&syntax);
                if (!test) return;
                auto op = test->operation;
                if ((op == double_ampersand && truth) || (op == double_pipe && !truth)) {
                    refine(values, test->left, truth);
                    refine(values, test->right, truth);
                    return;
                }
                if (!truth) {
                    const auto inverse = negated(op);
                    if (!inverse) return;
                    op = *inverse;
                }
                if (op == double_equals) {
                    refine_resource_status(values, test->left, test->right);
                    refine_resource_status(values, test->right, test->left);
                }
                if (op == double_equals || op == bang_equals) {
                    auto constrain_null = [&](node_id pointer, node_id other) {
                        const auto id = name(pointer);
                        if (id == none) return;
                        if (is_optional(type(pointer)) && std::holds_alternative<null_expression>(tree[ungroup(other)].value)) {
                            auto value = get(values, id);
                            value.present = op == bang_equals;
                            values[id] = value;
                            return;
                        }
                        if (op == double_equals && is_optional(type(pointer)) && is_integer(type(other)) &&
                            bound(other).conversion == implicit_conversion::optional_wrap) {
                            // Equality with a constant fixes both the tag and
                            // the payload. Inequality still admits absence.
                            if (auto known = constant_fact(bound(other).constant, type(other))) {
                                known->present = true;
                                values[id] = *known;
                            }
                            return;
                        }
                        if (!is_pointer(type(pointer)) || type(other) != type_symbol::null_pointer) return;
                        refine_pointer(values, id, op == bang_equals);
                    };
                    constrain_null(test->left, test->right);
                    constrain_null(test->right, test->left);
                }
                // Floating-point conversions can round away a difference
                // between two large integers. They establish no integer order.
                if (!is_integer(bound(test->left).converted_type()) || !is_integer(bound(test->right).converted_type())) return;
                auto constrain = [&](node_id left, node_id right, bool reverse) {
                    auto id = name(left);
                    if (id == none) id = length_receiver(left);
                    if (!is_integer(type(left)) || integer_width(type(left)) > 64) return;
                    const auto right_type = bound(right).converted_type();
                    right = ungroup(right);
                    const auto other = name(right);
                    const auto length = length_receiver(right);
                    if (other == none && length == none && std::holds_alternative<std::monostate>(bound(right).constant)) return;
                    const auto comparison = reverse ? reversed(op) : op;
                    const auto limit = read(values, right);
                    if (id == none) {
                        if (comparison == less && tracked_local(length) &&
                            bound(left).converted_type() == usize_type && right_type == usize_type) {
                            if (const auto offset = offset_index(left)) {
                                auto index = get(values, offset->first);
                                index.offset_bound = std::pair{ length, offset->second };
                                values[offset->first] = std::move(index);
                            }
                        }
                        const auto receiver = length_operand(left);
                        if (!receiver) return;
                        // Array .length is signed, but successful length reads are always nonnegative.
                        fact size{ { 0, domain(type(left)).hi } };
                        if (!contains(domain(bound(left).converted_type()), size.range) ||
                            !contains(domain(right_type), limit.range)) return;
                        restrict_value(size, comparison, limit);
                        const auto below = comparison == greater ? local_index(right) : none;
                        refine_field_length(values, *receiver, size.range, below);
                        return;
                    }
                    auto value = get(values, id);
                    if (comparison == less && !sequence(symbol_type(id))) value.below = length != none ? length : other;
                    if ((comparison == less || comparison == less_equals) && is_integer(symbol_type(id)) &&
                        contains(domain(bound(left).converted_type()), get(values, id).range) &&
                        contains(domain(right_type), limit.range)) {
                        constrain_upper(value, limit, comparison == less);
                        for (auto& [peer, counter] : values) {
                            const auto edge = counter.distances.find(id);
                            if (edge != counter.distances.end() && edge->second <= 0)
                                constrain_upper(counter, value, edge->second < 0);
                        }
                    } else restrict_value(value, comparison, limit);
                    values[id] = value;
                };
                constrain(test->left, test->right, false);
                constrain(test->right, test->left, true);
            }

            address advance(const state& values, node_id node, address p, const fact& index, bool subtract, bool access, bool trusted_pointer = false, std::size_t stride = 1) {
                if (p.inside && index.range == interval{ 0, 0 }) return p;
                const bool from_start = p.offset == interval{ 0, 0 };
                if (index.range != interval{ 0, 0 }) {
                    p.alignment = std::gcd(p.alignment, stride);
                    if (p.literal_address && index.range.lo == index.range.hi) {
                        const auto delta = static_cast<std::uint64_t>(index.range.lo) * stride;
                        *p.literal_address += subtract ? -delta : delta;
                    } else p.literal_address.reset();
                }
                p.offset = sum(p.offset, index.range, subtract);
                if (p.null && (access || p.offset != interval{ 0, 0 })) error(node, msg::invalid_address);
                if (p.null) return p;
                const bool symbolic = !subtract && from_start && p.count != none &&
                    (index.below == p.count || proves(index, access ? less : less_equals, get(values, p.count)));
                const auto last = p.length - (access ? 1 : 0);
                const bool outside = p.offset.hi < 0 || (p.length >= 0 && p.offset.lo > last);
                const bool uncertain = !trusted_pointer && (p.offset.lo < 0 || (!symbolic && (p.length < 0 || p.offset.hi > last)));
                if ((outside || uncertain) && diagnosing && !collecting) {
                    auto* issue = report_failure(node, language(outside ? msg::invalid_address : msg::unproven_index), {});
                    if (issue && from_start && access && !subtract && p.length > 0)
                        suggest_range(*issue, node, index, {0, last});
                }
                p.inside = symbolic && access;
                return p;
            }

            void check_pointer_access(node_id node, const address& p, type_symbol pointer, bool trusted) {
                if (p.null) return error(node, msg::invalid_address);
                const auto element = pointee(pointer);
                if (p.literal_address && (has_layout(element) || is_struct_type(element))) {
                    const auto alignment = context.declarations.layout_of(element).alignment;
                    if (alignment && *p.literal_address % alignment) return error(node, msg::misaligned_address);
                }
                if (trusted) return;
                if (points_to_volatile(pointer)) error(node, msg::unsafe_volatile);
                else if (!p.bounded) error(node, msg::unsafe_pointer_access);
                else if (p.storage_element != type_symbol::error && p.storage_element != element) error(node, msg::unsafe_pointee);
            }

            address dereference(const state& values, node_id node, address p, type_symbol pointer) {
                const bool trusted = tree[node].unsafe_context;
                check_pointer_access(node, p, pointer, trusted);
                if (!p.null && p.bounded) return advance(values, node, p, fact{ { 0, 0 } }, false, true, trusted);
                return p;
            }

            std::optional<node_id> borrowed_field(key id) const {
                if (id >= source.symbols.size()) return {};
                const auto* variable = std::get_if<variable_symbol>(&source.symbols[id].value);
                return variable ? variable->borrowed_field : std::nullopt;
            }

            bool borrowed_storage(key root) const {
                if (root >= source.symbols.size()) return false;
                const auto* param = std::get_if<parameter_symbol>(&source.symbols[root].value);
                return param && param->by_address();
            }

            // References in different bindings can designate the same object.
            // Keep the binding's lifetime, but never treat its local slot as
            // the identity of the object reached through a class reference.
            address object_address(state& values, node_id node) {
                node = ungroup(node);
                const auto& syntax = tree[node].value;
                if (const auto* op = std::get_if<unary_expression>(&syntax); op && op->operation == star)
                    return place(values, node, true);
                address result{ none, { 0, 0 }, 1, none, 0, false, true };
                result.nonnull = true;
                result.alignment = alignof(void*);
                if (std::holds_alternative<name_expression>(syntax) || std::holds_alternative<qualified_name_expression>(syntax)) {
                    if (const auto id = file.symbol_for(node)) {
                        result.lifetime = scope(id->index);
                        if (result.lifetime == none) {
                            const auto* variable = std::get_if<variable_symbol>(&context[*id].value);
                            if (!variable || !variable->read_only) result.lifetime = 0;
                        }
                    }
                } else evaluate(values, node);
                return result;
            }

            // Field addresses retain the lifetime and permissions of their
            // owner, but pointer arithmetic is confined to the field itself.
            address field_place(state& values, node_id node, const bound_operator& op) {
                const auto* member = std::get_if<unary_expression>(&tree[node].value);
                address base;
                if (is_class_type(op.operand_type)) {
                    base = object_address(values, member ? member->operand : node);
                    if (is_fixed_array(op.result_type)) base.length = fixed_length(op.result_type);
                    base.alignment = std::min<std::uint64_t>(base.alignment, context.declarations.layout_of(op.result_type).alignment);
                    const auto access = context.declarations.native_definition(op.operand_type).access.at(op.field_index);
                    base.writable = op.mapped_access.value_or(access) != field_access::val;
                    if (!base.writable && !op.mapped_access) {
                        const auto id = file.symbol_for(node);
                        const auto* variable = id ? std::get_if<variable_symbol>(&context[*id].value) : nullptr;
                        // Definite initialization checks constructor stores on each path.
                        base.writable = variable && std::get<variable_declaration>(tree[variable->declaration].value).constructing;
                    }
                    return base;
                }
                if (is_struct_pointer(op.operand_type)) {
                    fact receiver;
                    if (member) receiver = evaluate(values, member->operand);
                    else if (const auto id = file.symbol_for(node)) receiver = get(values, id->index);
                    base = dereference(values, node, receiver.ptr, op.operand_type);
                } else if (member) {
                    base = place(values, member->operand);
                } else {
                    const auto id = file.symbol_for(node)->index;
                    if (const auto field = borrowed_field(id)) base = place(values, *field);
                    else base = { id, { 0, 0 }, 1, none, scope(id), false, true };
                }
                // Packing can weaken even the alignment of a nested record.
                // The field address preserves only the alignment shared by
                // the incoming address and this field's byte offset.
                const bool indirect = is_struct_pointer(op.operand_type);
                const auto owner = indirect ? pointee(op.operand_type) : op.operand_type;
                const auto layout = context.declarations.layout_of(owner);
                if (!member && !indirect && base.path.empty() && !borrowed_storage(base.root)) base.alignment = layout.alignment;
                if (op.field_index < layout.offsets.size())
                    base.alignment = std::gcd(base.alignment, layout.offsets[op.field_index]);
                base.shared_path |= context.declarations.native_definition(owner).is_union || is_fixed_array(op.result_type);
                base.path.push_back(op.field_index);
                if (op.storage_path) {
                    base.alignment = std::gcd(base.alignment, context.declarations.storage_offset(*op.storage_path));
                    for (const auto& step : *op.storage_path) {
                        base.shared_path |= is_fixed_array(step.owner);
                        base.path.push_back(step.index);
                    }
                }
                base.origin.reset();
                base.trailing_bytes = 0;
                base.storage_element = type_symbol::error;
                base.literal_address.reset();
                base.offset = { 0, 0 };
                base.length = is_fixed_array(op.result_type) ? fixed_length(op.result_type) : 1;
                base.count = none;
                base.inside = false;
                return base;
            }

            static void store_field(fact& owner, const field_path& path, type_symbol type, const fact& value) {
                // Preserve the conservative bound of an aliased or clobbered
                // object. Known links can instead be replaced or disconnected.
                owner.unknown_link_lifetime = owner.untracked_lifetime();
                if (is_struct_type(type)) {
                    owner.unknown_link_lifetime = std::min(owner.unknown_link_lifetime, value.untracked_lifetime());
                    std::erase_if(owner.links, [&](const auto& item) { return has_field_prefix(item.first, path); });
                    for (const auto& [suffix, link] : value.links) {
                        auto full = path;
                        full.insert(full.end(), suffix.begin(), suffix.end());
                        owner.links[std::move(full)] = link;
                    }
                } else if (is_pointer(type) || value.ptr.lifetime != none) {
                    owner.links[path] = value.ptr;
                } else {
                    owner.links.erase(path);
                }
                owner.ptr.lifetime = owner.unknown_link_lifetime;
                for (const auto& [field, link] : owner.links)
                    owner.ptr.lifetime = std::min(owner.ptr.lifetime, link.lifetime);
            }

            fact load_field(const state& values, node_id node, const fact& owner, const field_path& path) const {
                auto result = read(values, node);
                const auto unknown = owner.untracked_lifetime();
                if (is_struct_type(type(node))) {
                    result.unknown_link_lifetime = unknown;
                    result.ptr.lifetime = unknown;
                    for (const auto& [full, link] : owner.links) {
                        if (!has_field_prefix(full, path)) continue;
                        result.links.emplace(field_path(full.begin() + path.size(), full.end()), link);
                        result.ptr.lifetime = std::min(result.ptr.lifetime, link.lifetime);
                    }
                } else if (const auto it = owner.links.find(path); it != owner.links.end()) {
                    result.ptr = it->second;
                } else if (is_pointer(type(node))) {
                    result.ptr.lifetime = unknown;
                }
                return result;
            }

            fact load_place(const state& values, node_id node, const address& p) {
                if (p.allocation_owner != none) {
                    const auto& storage = values.at(p.allocation_owner).storage;
                    if (!storage || !storage->live) error(node, msg::ownership_released);
                    else if (!tree[node].unsafe_context && !storage->can_read(p.offset))
                        error(node, msg::allocation_uninitialized);
                }
                if (!p.readable) error(node, msg::range_permission);
                if (p.root == none) {
                    auto result = read(values, node);
                    if (p.lifetime != none && context.declarations.contains_pointer(type(node)))
                        result.ptr.lifetime = std::min(result.ptr.lifetime, p.lifetime);
                    return result;
                }
                if (!p.path.empty()) return load_field(values, node, get(values, p.root), p.path);
                if (type(node) == symbol_type(p.root)) return get(values, p.root);
                auto result = read(values, node);
                // Local fixed arrays can refer to existing storage for the array's scope.
                // A dynamic index loses the identity of the original referent.
                if (is_fixed_array(optional_base(symbol_type(p.root))) && context.declarations.contains_pointer(type(node)))
                    result.ptr.lifetime = std::min(result.ptr.lifetime, scope(p.root));
                return result;
            }

            // Record only bounds established by the settled dataflow pass.
            // An unrestricted integer domain does not imply a buffer size.
            std::unordered_map<key, memory_extent> indexed_extents;

            void apply_memory_extent(const function_symbol& fn, key position, const memory_extent& extent, address& base) const {
                // Recheck the access against the published contract. Only grant
                // permissions whose complete extent was exported to callers.
                const auto& requirements = contracts_of(fn).memory;
                const bool read = std::ranges::contains(requirements, memory_requirement{ position, instruction_kind::readable, extent });
                const bool write = std::ranges::contains(requirements, memory_requirement{ position, instruction_kind::writable, extent });
                if (!read && !write) return;
                base.readable = read;
                base.writable = write;
                base.bounded = true;
                if (const auto* size = std::get_if<decimal_bound>(&extent)) base.length = size->magnitude;
                else base.count = fn.parameters[std::get<key>(extent)].index;
            }

            void infer_indexed_extent(node_id node, const subscript_expression& item, const fact& index, address& base) {
                if (!diagnosing || !current_function || index.range.lo < 0 ||
                    !context.function_syntax(*current_function).unsafe_call) return;
                const auto& fn = std::get<function_symbol>(context[*current_function].value);
                const auto position = parameter_position(fn, item.array);
                if (position == none || integer_width(type(item.index)) > 64) return;
                memory_extent extent;
                const auto count = std::ranges::find(fn.parameters, index.below, &symbol_id::index);
                if (count != fn.parameters.end() && is_unsigned_integer(symbol_type(count->index)) &&
                    integer_width(symbol_type(count->index)) <= 64) {
                    extent = key(count - fn.parameters.begin());
                } else if (index.range.hi < UINT64_MAX &&
                           (index.range.lo == index.range.hi || index.range.hi < domain(type(item.index)).hi)) {
                    extent = literal(index.range.hi + 1);
                } else return;
                if (collecting) indexed_extents.insert_or_assign(node.index, extent);
                else apply_memory_extent(fn, position, extent, base);
            }

            // Confine the proof to a direct load or store. Giving it to &p[i]
            // would allow that address to outlive a later deallocation.
            void apply_allocation(const state& values, node_id pointer, address& base) {
                const auto id = name(pointer);
                const auto it = values.find(id);
                if (it == values.end() || !it->second.storage) return;
                const auto& storage = *it->second.storage;
                if (storage.requires_nonnull && !it->second.ptr.nonnull) return;
                base.allocation_owner = id;
                base.bounded = true;
                base.count = storage.count;
                if (storage.length) base.length = *storage.length;
            }

            void record_span_proof(node_id node, node_id array, const fact& storage, const fact& index) {
                if (!checks || !diagnosing || !current_function || context.function_syntax(*current_function).contracts.constant_time) return;
                const auto owner = name(array);
                if (!layout.scopes.contains(owner) || layout.exposed.contains(owner)) return;
                const auto* local = std::get_if<variable_symbol>(&source.symbols[owner].value);
                if (!local || !local->read_only || local->alias() || storage.span_extent == none) return;
                // The extent is a snapshot, even if the count is reassigned.
                fact length{ storage.range };
                length.origin = storage.span_extent;
                if (index.range.lo >= 0 && contains(domain(usize_type), index.range) && proves(index, less, length))
                    checks->proven_span_indices.insert(node.index);
            }

            address place(state& values, node_id node, bool direct_access = false) {
                node = ungroup(node);
                const auto& syntax = tree[node].value;
                if (const auto id = name(node); id != none) {
                    if (const auto field = borrowed_field(id)) return place(values, *field, direct_access);
                    if (is_fixed_array(type(node))) return get(values, id).ptr;
                    return { id, { 0, 0 }, 1, none, scope(id), false, true };
                }
                if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    const bool fixed = is_fixed_array(type(item->array));
                    // An unwrapped local is still inline storage. A cast or
                    // another temporary owns its elements only until the end
                    // of this expression. Evaluate the base exactly once.
                    const auto& array = bound(item->array);
                    const bool class_field = array.operation && array.operation->operation == dot && is_class_type(array.operation->operand_type);
                    const bool projected = fixed && (array.category == value_category::lvalue || class_field);
                    auto storage = projected ? fact{} : evaluate(values, item->array);
                    auto base = projected ? place(values, item->array, direct_access) : storage.ptr;
                    if (fixed) {
                        if (!projected) base.lifetime = 0;
                        base.length = fixed_length(type(item->array));
                        base.bounded = true;
                        base.origin = { evaluation_result::pointer_origin::kind::expression, node.index };
                    }
                    if (is_array_type(type(item->array))) {
                        base.origin = { evaluation_result::pointer_origin::kind::array, node.index };
                        base.bounded = true;
                        if (!direct_access) {
                            const auto owner = sequence_name(item->array);
                            const auto* var = owner == none ? nullptr : std::get_if<variable_symbol>(&source.symbols[owner].value);
                            base.lifetime = owner == none || (scope(owner) == none && (!var || !var->read_only)) ? 0 : scope(owner);
                        }
                    }
                    auto index = evaluate(values, item->index);
                    if (direct_access && is_pointer(type(item->array))) apply_allocation(values, item->array, base);
                    if (const auto ptr = context.declarations.span_pointer(type(item->array)); ptr != type_symbol::error) {
                        // The emitted check bounds a dynamic index by the captured length.
                        // An address obtained by indexing is valid for that element only.
                        if (index.range.lo >= storage.range.hi) error(item->index, msg::invalid_address);
                        record_span_proof(node, item->array, storage, index);
                        address element;
                        element.lifetime = storage.ptr.lifetime;
                        element.bounded = true;
                        element.length = 1;
                        element.writable = !points_to_const(ptr);
                        return element;
                    }
                    if (is_array_type(type(item->array)) || is_text(type(item->array))) {
                        base.count = sequence_name(item->array);
                        if (const auto offset = offset_index(item->index); offset && base.count != none) {
                            const auto guard = values.find(offset->first);
                            if (guard != values.end() && guard->second.offset_bound == std::pair{ base.count, offset->second })
                                index.below = base.count;
                        }
                        if (base.length < 0) {
                            if (auto length = known_length(context, file, tree.nodes, item->array)) base.length = *length;
                            else if (index.range.lo >= 0 && (index.range.hi < storage.range.lo || (base.count == none && below_field_length(values, *item)))) {
                                // The guard proves this access only. It does not give the exact length.
                                base.offset = index.range;
                                base.inside = true;
                                return base;
                            }
                        }
                    }
                    if (is_pointer(type(item->array)) && !base.bounded)
                        infer_indexed_extent(node, *item, index, base);
                    const bool pointer = is_pointer(type(item->array));
                    if (pointer) {
                        if (base.null) {
                            error(node, msg::invalid_address);
                            return base;
                        }
                        check_pointer_access(node, base, type(item->array), tree[node].unsafe_context);
                    }
                    if (is_fixed_array(type(item->array)) && base.offset == interval{ 0, 0 } && base.length > 0) {
                        require(values, item->index, index, greater_equals, constant(0));
                        require(values, item->index, index, less, constant(base.length));
                    }
                    const auto stride = pointer ? pointer_stride(base, type(item->array)) : 1;
                    return advance(values, item->index, base, index, false, true, pointer && (tree[node].unsafe_context || !base.bounded), stride);
                }
                const auto& op = bound(node).operation;
                if (op && op->operation == dot && (is_struct_pointer(op->operand_type) || is_native_type(op->operand_type)))
                    return field_place(values, node, *op);
                const auto* unary = std::get_if<unary_expression>(&syntax);
                if (unary && (unary->operation == unwrap || unary->operation == safe_unwrap)) {
                    auto location = place(values, unary->operand, direct_access);
                    if (unary->operation == safe_unwrap) guard_chain(values, unary->operand);
                    return location;
                }
                if (!unary || unary->operation != star) return {};
                auto pointer = evaluate(values, unary->operand);
                if (direct_access) apply_allocation(values, unary->operand, pointer.ptr);
                if (!pointer.ptr.bounded && current_function && diagnosing && !collecting) {
                    const auto& fn = std::get<function_symbol>(context[*current_function].value);
                    const auto position = parameter_position(fn, unary->operand);
                    if (position != none) apply_memory_extent(fn, position, decimal_bound{ 1, false }, pointer.ptr);
                }
                return dereference(values, node, pointer.ptr, type(unary->operand));
            }

            fact calculate(const state& values, node_id node, token_kind op, fact left, fact right, type_symbol lhs, node_id operand_node) {
                const auto rhs = type(operand_node);
                if ((op == slash || op == percent) && is_integer(type(node)) && diagnosing) {
                    if (right.range == interval{ 0, 0 }) {
                        if (!collecting) {
                            if (auto* issue = report_failure(operand_node, language(msg::zero_divisor), { proof::check::divisor }))
                                literal_choices(*issue, operand_node, bang_equals, constant(0));
                        }
                    } else if (!require(values, operand_node, right, bang_equals, constant(0), {}, { proof::check::divisor }) && current_function) {
                        const auto& contracts = context.function_syntax(*current_function).contracts;
                        // Checked division has no runtime zero test. An obligation
                        // that cannot be expressed as a precondition still needs proof.
                        if (contracts.constant_time) {
                            error(operand_node, msg::constant_time_divisor, { proof::check::divisor });
                        } else if (contracts.accepts_all) {
                            if (integer_parameter(right)) {
                                const auto& name = source.symbols[right.origin].name;
                                if (auto* issue = contract_error(operand_node, msg::requires_all_zero, name, { proof::check::divisor })) {
                                    if (position(right) != none) issue->detail = binding_diagnostic::input_requirement{operand_node, name + " != 0"};
                                    else if (this->name(operand_node) == right.origin)
                                        issue->detail = binding_diagnostic::input_requirement{operand_node, name + " != 0", file.symbol_for(ungroup(operand_node))};
                                }
                            } else if (!collecting) {
                                auto* issue = report_failure(operand_node, language(msg::unknown_divisor), { proof::check::divisor });
                                const auto id = file.symbol_for(ungroup(operand_node));
                                if (issue && id && name(operand_node) != none)
                                    issue->detail = binding_diagnostic::input_requirement{operand_node, context[*id].name + " != 0", id};
                            }
                        }
                    }
                }
                // An optional pointer containing a null address is still
                // present. Never apply raw pointer facts to an optional tag.
                if ((op == double_equals || op == bang_equals) && (is_optional(lhs) || is_optional(rhs)))
                    return read(values, node);
                if (is_pointer(lhs) || is_pointer(rhs)) {
                    if (is_pointer(type(node))) {
                        if (!is_pointer(lhs)) std::swap(left, right);
                        left.ptr = advance(values, node, left.ptr, right, op == minus, false, tree[node].unsafe_context, pointer_stride(left.ptr, type(node)));
                        return left;
                    }
                    if ((op == double_equals || op == bang_equals) && (left.ptr.null || right.ptr.null)) {
                        const auto& other = left.ptr.null ? right.ptr : left.ptr;
                        if (other.null || other.nonnull) return constant(other.null == (op == double_equals) ? 1 : 0);
                    }
                    if (op != double_equals && op != bang_equals && !(left.ptr.null && right.ptr.null && op == minus) &&
                        (left.ptr.root == none || left.ptr.root != right.ptr.root || left.ptr.path != right.ptr.path)) error(node, msg::pointer_sequence);
                }
                fact result;
                result.range = domain(type(node));
                const auto output = type(node);
                if (output == type_symbol::boolean && is_integer(lhs) && is_integer(rhs)) {
                    const auto comparison_type = bound(operand_node).converted_type();
                    const auto bounds = domain(comparison_type);
                    if (const auto inverse = negated(op); inverse && is_integer(comparison_type) &&
                        contains(bounds, left.range) && contains(bounds, right.range)) {
                        if (proves_comparison(left, op, right)) return constant(1);
                        if (proves_comparison(left, *inverse, right)) return constant(0);
                    }
                }
                if (op == plus && is_text(output)) {
                    const auto size = sum(left.range, right.range);
                    if (size.lo >= 0 && size.lo <= result.range.hi)
                        return sized_value({ size.lo, std::min(size.hi, result.range.hi) });
                    return result;
                }
                if (!is_integer(output) || integer_width(output) > 64 || !is_integer(lhs) || !is_integer(rhs)) return result;
                const auto a = left.range;
                const auto b = right.range;
                const auto limits = result.range;
                if (a.lo > a.hi || b.lo > b.hi || !contains(limits, a) || (!is_shift(op) && !contains(limits, b))) return result;
                const bool fixed_a = a.lo == a.hi;
                const bool fixed_b = b.lo == b.hi;
                if (op == plus || op == minus) {
                    if (op == minus && proves(left, double_equals, right)) return constant(0);
                    const auto mathematical = sum(a, b, op == minus);
                    result.range = wrapped(mathematical, limits);
                    if (contains(limits, mathematical)) {
                        const number_type delta = op == minus ? -b.lo : b.hi;
                        if (delta <= 0) constrain_upper(result, left, delta < 0);
                        if (op == plus && a.hi <= 0) constrain_upper(result, right, a.hi < 0);
                    }
                    if (fixed_b) result.linear = transform(left, output, 1, op == minus ? -b.lo : b.lo);
                    else if (fixed_a) result.linear = transform(right, output, op == minus ? -1 : 1, a.lo);
                    else if (left.origin != none && left.origin == right.origin && op == plus)
                        result.linear = transform(left, output, 2, 0);
                } else if (op == star) {
                    auto range = product(a, b);
                    if (proves(left, double_equals, right)) range.lo = std::max(number_type(0), range.lo);
                    result.range = wrapped(range, limits);
                    if (fixed_b) result.linear = transform(left, output, b.lo, 0);
                    else if (fixed_a) result.linear = transform(right, output, a.lo, 0);
                } else if (op == slash) {
                    result.range = quotient(a, b, limits);
                    if (fixed_b && (b.lo == 1 || b.lo == -1)) result.linear = transform(left, output, b.lo, 0);
                } else if (op == percent) {
                    result.range = remainder(a, b, limits);
                    if (b.lo > 0) constrain_upper(result, right, true);
                } else if (op == ampersand || op == token_kind::pipe || op == hat) {
                    result.range = bitwise(op, a, b, limits);
                    if (op == ampersand) {
                        if (a.lo >= 0) constrain_upper(result, left, false);
                        if (b.lo >= 0) constrain_upper(result, right, false);
                    }
                } else if (is_shift(op) && fixed_b) {
                    const auto width = integer_width(output);
                    const auto count = static_cast<unsigned>((b.lo % width + width) % width);
                    const number_type scale = number_type(1) << count;
                    if (op == shift_left) {
                        result.range = wrapped(product(a, { scale, scale }), limits);
                        result.linear = transform(left, output, scale, 0);
                    } else {
                        auto shift = [&](number_type n) -> number_type {
                            return n < 0 ? -1 - ((-1 - n) / scale) : n / scale;
                        };
                        result.range = { shift(a.lo), shift(a.hi) };
                    }
                }
                return result;
            }

            // A general summary may include fallback returns that a particular
            // caller cannot reach. Revisit one body at most one level deep,
            // caching the last argument ranges per call site during this pass.
            std::optional<interval> specialized_bounds(node_id node, symbol_id target, std::span<const fact> inputs) {
                if (!supplied.empty() || inputs.empty() || target == current_function) return {};
                const auto& fn = std::get<function_symbol>(context[target].value);
                const bool size = sequence(fn.return_type);
                if (!size && (!is_integer(fn.return_type) || integer_width(fn.return_type) > 64 ||
                              contracts_of(fn).linear || contracts_of(fn).returned_parameters.size() == 1)) return {};
                const auto& declaration = context.function_syntax(target);
                if (declaration.external() || !declaration.patterns.empty() || !declaration.machine_target.empty() ||
                    declaration.has_constant_parameters()) return {};
                std::vector<interval> ranges;
                for (key i = 0; i < inputs.size(); ++i) {
                    const auto& item = context[fn.parameters[i]];
                    const auto& param = std::get<parameter_symbol>(item.value);
                    if (param.borrow != borrow_kind::none || (!is_integer(param.type) && !sequence(param.type) &&
                                                              param.type != type_symbol::boolean)) continue;
                    const auto base = limits(item, param.type);
                    const auto range = inputs[i].range;
                    if (range.lo > range.hi || !contains(base, range) || range == base) continue;
                    if (ranges.empty()) ranges.resize(inputs.size());
                    ranges[i] = range;
                }
                if (ranges.empty()) return {};
                auto& cached = calls[node.index];
                if (cached.arguments == ranges) return cached.result;
                cached = { std::move(ranges), {} };
                const auto& unit = context.files[target.file_index];
                if (!layouts[target.file_index] || !function_body(unit).flow_for(fn.declaration)) return {};
                memory_checker callee(context, layouts, target.file_index, unit.evaluated, diagnostics);
                callee.trial = trial;
                callee.supplied = cached.arguments;
                inferred_contracts local;
                callee.collecting = &local;
                callee.run(fn.declaration);
                cached.result = size ? callee.exits.lengths : callee.exits.range;
                return cached.result;
            }

            key parameter_position(const function_symbol& fn, node_id node) const {
                const auto id = name(node);
                const auto it = std::ranges::find(fn.parameters, id, &symbol_id::index);
                return it == fn.parameters.end() ? none : key(it - fn.parameters.begin());
            }

            std::optional<memory_extent> argument_extent(const function_symbol& fn, node_id node) const {
                if (const auto index = parameter_position(fn, node); index != none) {
                    const auto t = symbol_type(fn.parameters[index].index);
                    if (is_unsigned_integer(t) && integer_width(t) <= 64) return index;
                    return {};
                }
                const auto value = bound(node).converted_constant();
                if (const auto* n = std::get_if<sized_integer>(&value); n && integer_width(n->type) <= 64 && !n->decimal.starts_with('-'))
                    return decimal_bound{ n->low_bits(), false };
                if (const auto* n = std::get_if<std::int32_t>(&value); n && *n >= 0)
                    return decimal_bound{ static_cast<std::uint64_t>(*n), false };
                return {};
            }

            // Preserve the distinction between parameters that must not alias.
            // If two such arguments map to one parameter, the caller's own
            // disjointness check could no longer express that obligation.
            std::vector<memory_requirement> forward_memory(const function_symbol& caller, const function_symbol& callee,
                                                            const call_expression& call) const {
                if (call.arguments.size() != callee.parameters.size()) return {};
                std::unordered_map<key, key> forwarded;
                auto result = contracts_of(callee).memory;
                for (auto& requirement : result) {
                    const auto pointer = parameter_position(caller, call.arguments[requirement.pointer]);
                    if (pointer == none) return {};
                    const auto [it, inserted] = forwarded.emplace(pointer, requirement.pointer);
                    if (!inserted && it->second != requirement.pointer) return {};
                    requirement.pointer = pointer;
                    if (requirement.other) {
                        const auto second = parameter_position(caller, call.arguments[*requirement.other]);
                        if (second == none || second == pointer) return {};
                        requirement.other = second;
                    }
                    if (const auto* count = std::get_if<key>(&requirement.extent)) {
                        const auto size = argument_extent(caller, call.arguments[*count]);
                        if (!size) return {};
                        requirement.extent = *size;
                    }
                }
                return result;
            }

            // A nonempty summary certifies the whole unsafe body. Collect the
            // union over all paths, including early exits. Only scalar effects
            // and nonescaping pointers can be expressed by this contract.
            std::unordered_map<key, comparison_contract> assumed_comparisons;

            std::vector<memory_requirement> infer_memory(const function_symbol& fn, inferred_contracts& summary) const {
                const auto& declaration = context.function_syntax(*current_function);
                if (!declaration.unsafe_call || !declaration.body() || fn.variadic ||
                    native_memory(fn.return_type) || is_reference_type(fn.return_type) || is_string_view(fn.return_type)) return {};

                for (auto id : fn.parameters) {
                    const auto& param = std::get<parameter_symbol>(context[id].value);
                    if (param.borrow != borrow_kind::none) return {};
                    if (is_pointer(param.type)) {
                        const auto element = pointee(param.type);
                        if (!has_layout(element) || is_pointer(element) || points_to_volatile(param.type)) return {};
                    } else if (!is_integer(param.type) && !is_enum_type(param.type) &&
                               !is_floating(param.type) && param.type != type_symbol::boolean) return {};
                }

                std::vector<memory_requirement> result;
                std::vector<comparison_contract> comparisons;
                auto add = [&](memory_requirement requirement) {
                    if (!std::ranges::contains(result, requirement)) result.push_back(requirement);
                };
                // Walk parents before children so a dereference can distinguish
                // plain stores from loads and read-modify-write operations.
                std::unordered_map<key, token_kind> stores;
                auto access = [&](key node, key pointer, memory_extent size) {
                    const auto store = stores.find(node);
                    if (store == stores.end() || store->second != equals)
                        add({ pointer, instruction_kind::readable, size });
                    if (store != stores.end()) add({ pointer, instruction_kind::writable, size });
                };
                const auto first = first_member_node(tree, fn.declaration);
                if (!first) return {};
                for (key i = fn.declaration.index; i > *first;) {
                    const node_id node{ --i };
                    const auto& syntax = tree[node].value;
                    if (node.index == tree.root.index) break;
                    if (std::holds_alternative<qualified_name_expression>(syntax) ||
                        std::holds_alternative<assembly_expression>(syntax) ||
                        std::holds_alternative<throw_statement>(syntax)) return {};
                    if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                        const auto target = ungroup(assignment->target);
                        if (!file.expression_for(target) || parameter_position(fn, target) != none || is_pointer(type(target))) return {};
                        stores.emplace(target.index, assignment->operation);
                    }
                    if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                        if (!file.expression_for(var->initializer) || is_pointer(type(var->initializer))) return {};
                    }
                    const auto* expression = file.expression_for(node);
                    if (!expression) {
                        if (std::holds_alternative<call_expression>(syntax)) return {};
                        continue;
                    }
                    if (std::holds_alternative<name_expression>(syntax)) {
                        const auto id = file.symbol_for(node);
                        if (!id || id->file_index != current_function->file_index || scope(id->index) == none) return {};
                        if (is_pointer(expression->type) && parameter_position(fn, node) == none) return {};
                    } else if (is_pointer(expression->type) && !std::holds_alternative<parenthesized_expression>(syntax)) {
                        // No address fabrication, escaping pointer slots or casts.
                        return {};
                    }
                    if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                        if (unary->operation == open_parenthesis && is_pointer(type(unary->operand))) return {};
                        if (unary->operation == star) {
                            const auto pointer = parameter_position(fn, unary->operand);
                            if (pointer == none) return {};
                            access(i, pointer, decimal_bound{ 1, false });
                        }
                    }
                    if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                        if (const auto it = indexed_extents.find(i); it != indexed_extents.end()) {
                            const auto pointer = parameter_position(fn, item->array);
                            if (pointer == none) return {};
                            access(i, pointer, it->second);
                        }
                    }
                    const auto* call = std::get_if<call_expression>(&syntax);
                    if (!call) continue;
                    if (memory_predicate(call->instruction)) continue;
                    if (call->instruction == instruction_kind::assume) {
                        std::vector<node_id> terms{ call->arguments.front() };
                        while (!terms.empty()) {
                            const auto term = ungroup(terms.back());
                            terms.pop_back();
                            const auto& item = tree[term].value;
                            if (const auto* op = std::get_if<binary_expression>(&item); op && op->operation == double_ampersand) {
                                terms.push_back(op->right);
                                terms.push_back(op->left);
                                continue;
                            }
                            if (const auto it = assumed_comparisons.find(term.index); it != assumed_comparisons.end()) {
                                comparisons.push_back(it->second);
                                continue;
                            }
                            const auto* predicate = std::get_if<call_expression>(&item);
                            if (!predicate || !memory_predicate(predicate->instruction)) return {};
                            const auto pointer = parameter_position(fn, predicate->arguments.front());
                            const auto size = argument_extent(fn, predicate->arguments.back());
                            if (pointer == none || !size) return {};
                            add({ pointer, predicate->instruction, *size });
                        }
                        continue;
                    }
                    // A forwarding function can inherit a complete summary. An
                    // opaque call, including any foreign call, could retain an address.
                    const auto target = file.symbol_for(node);
                    if (!target || call->instruction != instruction_kind::none) return {};
                    const auto* callee = std::get_if<function_symbol>(&context[*target].value);
                    if (!callee) return {};
                    if (tree[node].unsafe_context) {
                        const auto& declared = context.function_syntax(*target).contracts;
                        if (!declared.ownership.empty() || !contracts_of(*callee).owned_parameters.empty() ||
                            std::ranges::any_of(conditions_for(*target), [](const auto& test) { return test.safety; })) return {};
                    }
                    const auto forwarded = forward_memory(fn, *callee, *call);
                    if (forwarded.empty()) return {};
                    for (const auto& requirement : forwarded) add(requirement);
                }
                // Publish only after every operation has been accounted for.
                for (const auto& test : comparisons) {
                    if (!std::ranges::contains(declaration.contracts.conditions, test) &&
                        !std::ranges::contains(summary.conditions, test)) summary.conditions.push_back(test);
                }
                summary.checked_call = !result.empty() || !comparisons.empty();
                return result;
            }

            bool covers(const state& values, const address& p, const fact& limit, key length) const {
                if (!p.bounded || p.offset.lo < 0 || limit.range.lo < 0) return false;
                if (p.length >= 0 && p.offset.hi + limit.range.hi <= p.length) return true;
                if (p.inside && limit.range.hi <= 1) return true;
                if (p.offset != interval{ 0, 0 } || p.count == none) return false;
                return p.count == length || proves(limit, less_equals, get(values, p.count));
            }

            struct accessed_range {
                const address& base;
                key parameter;
                bool write;
                number_type bytes;
                std::size_t stride;
                number_type minimum_bytes;
            };

            static bool overlap(const accessed_range& a, const accessed_range& b) {
                if (a.base.root == none || a.base.root != b.base.root || a.base.path != b.base.path ||
                    a.base.rebased || b.base.rebased || a.minimum_bytes <= 0 || b.minimum_bytes <= 0) return false;
                return a.base.offset.lo * a.stride + a.minimum_bytes > b.base.offset.hi * b.stride &&
                       b.base.offset.lo * b.stride + b.minimum_bytes > a.base.offset.hi * a.stride;
            }

            static bool separate(const accessed_range& a, const accessed_range& b) {
                if (a.base.root == none || b.base.root == none) return false;
                if (a.base.root != b.base.root) return true;
                if (a.base.path != b.base.path) {
                    // Ordinary siblings are separate, but a record overlaps
                    // its fields and different union members can overlap.
                    if (a.base.shared_path || b.base.shared_path) return false;
                    return !has_field_prefix(a.base.path, b.base.path) && !has_field_prefix(b.base.path, a.base.path);
                }
                if (a.base.rebased || b.base.rebased) return false;
                return a.base.offset.hi * a.stride + a.bytes <= b.base.offset.lo * b.stride ||
                       b.base.offset.hi * b.stride + b.bytes <= a.base.offset.lo * a.stride;
            }

            // A reference designates one location in the element coordinates of its
            // path. A raw pointer argument alone promises no minimum extent.
            static accessed_range loan_range(const address& location, borrow_kind kind) {
                return { location, none, kind == borrow_kind::mut, 1, 1, kind == borrow_kind::none ? 0 : 1 };
            }

            void check_memory_call(const state& values, node_id node, const call_expression& call,
                                   const function_symbol& fn, std::span<const fact> inputs,
                                   std::span<const memory_requirement> requirements) {
                if (!diagnosing || collecting || requirements.empty()) return;
                const bool trusted = tree[node].unsafe_context;
                // An audited forwarding body has already mapped every callee
                // requirement (including disjointness) onto its own parameters.
                if (current_function) {
                    const auto& caller = std::get<function_symbol>(context[*current_function].value);
                    if (!contracts_of(caller).memory.empty()) {
                        const auto forwarded = forward_memory(caller, fn, call);
                        // A wrapper may have reassigned a parameter before forwarding.
                        const auto original = [&](key i) {
                            const auto id = name(call.arguments[i]);
                            return id != none && inputs[i].resource == id;
                        };
                        const bool unchanged = std::ranges::all_of(requirements, [&](const auto& r) {
                            if (!original(r.pointer) || (r.other && !original(*r.other))) return false;
                            const auto* n = std::get_if<key>(&r.extent);
                            return !n || name(call.arguments[*n]) == none || inputs[*n].origin == name(call.arguments[*n]);
                        });
                        if (unchanged && !forwarded.empty() && std::ranges::all_of(forwarded, [&](const auto& requirement) {
                            return std::ranges::contains(contracts_of(caller).memory, requirement);
                        })) return;
                    }
                }

                // Argument evaluation can overwrite a count after a pointer
                // snapshot was taken. Numerical bounds remain valid, but a
                // symbolic count must still refer to the same value.
                const bool stable = std::ranges::all_of(call.arguments, [&](node_id arg) {
                    const auto& syntax = tree[ungroup(arg)].value;
                    return std::holds_alternative<name_expression>(syntax) || std::holds_alternative<literal_expression>(syntax);
                });
                auto conflict = [&](const accessed_range& a, const accessed_range& b) {
                    if (!trusted) return !separate(a, b);
                    if (a.minimum_bytes > 0 && b.minimum_bytes > 0 && stable) {
                        const auto first = name(call.arguments[a.parameter]);
                        if (first != none && first == name(call.arguments[b.parameter])) return true;
                    }
                    return overlap(a, b);
                };
                std::vector<accessed_range> ranges;
                for (const auto& requirement : requirements) {
                    const auto index = requirement.pointer;
                    const auto& pointer = inputs[index].ptr;
                    const auto* count = std::get_if<key>(&requirement.extent);
                    const auto limit = count ? inputs[*count] : constant(std::get<decimal_bound>(requirement.extent).magnitude);
                    if (requirement.access == instruction_kind::aligned) {
                        if (!trusted && !pointer.null && pointer.alignment < limit.range.hi) return error(call.arguments[index], msg::unsafe_alignment);
                        continue;
                    }
                    if (limit.range == interval{ 0, 0 }) continue;
                    const bool write = requirement.access == instruction_kind::writable;
                    auto range = [&](key i) {
                        const auto type = std::get<parameter_symbol>(context[fn.parameters[i]].value).type;
                        const auto width = context.declarations.layout_of(pointee(type)).size;
                        return accessed_range{ inputs[i].ptr, i, write, limit.range.hi * width, width, limit.range.lo * width };
                    };
                    const auto current = range(index);
                    if (requirement.other) {
                        const auto other = range(*requirement.other);
                        if (conflict(current, other)) return error(node, msg::unsafe_overlap);
                        continue;
                    }
                    if (write ? !pointer.writable : !pointer.readable) return error(call.arguments[index], msg::range_permission);
                    const auto parameter = std::get<parameter_symbol>(context[fn.parameters[index]].value).type;
                    if (is_pointer(parameter) && pointee(parameter) != type_symbol::void_type && !pointer.null && (pointer.bounded || pointer.literal_address))
                        check_pointer_access(call.arguments[index], pointer, parameter, trusted);
                    auto base = pointer;
                    if (!stable) base.count = none;
                    const auto length = count && stable ? name(call.arguments[*count]) : none;
                    const bool invalid = limit.range.lo > 0 && (base.null || base.offset.hi < 0 ||
                        (base.length >= 0 && base.offset.lo + limit.range.lo > base.length));
                    if (invalid || (!trusted && (base.null || !covers(values, base, limit, length))))
                        return error(call.arguments[index], write ? msg::unsafe_write_range : msg::unsafe_read_range);

                    for (const auto& previous : ranges) {
                        if (previous.parameter == index || !(write || previous.write)) continue;
                        if (conflict(previous, current)) return error(node, msg::unsafe_overlap);
                    }
                    ranges.push_back(current);
                }
            }

            fact assume_range(state& values, node_id node, const call_expression& call, bool trusted) {
                const auto pointer = call.arguments.front();
                const auto count = call.arguments.back();
                auto result = evaluate(values, pointer);
                const auto limit = evaluate(values, count);
                auto& p = result.ptr;
                const bool legacy = call.instruction == instruction_kind::assume_bounds;
                const bool read = legacy || call.instruction == instruction_kind::readable;
                const bool write = (legacy && !points_to_const(type(pointer))) || call.instruction == instruction_kind::writable;
                const auto length = name(count);
                const bool known = covers(values, p, limit, length);
                if (p.null && limit.range.lo > 0) error(node, msg::invalid_address);
                if (p.bounded && !known && limit.range.hi != 0) error(count, msg::unproven_index);
                const bool permitted = (!read || p.readable) && (!write || p.writable);
                if (limit.range.lo > 0 && !p.null && p.literal_address)
                    check_pointer_access(pointer, p, type(pointer), true);
                if (!trusted && limit.range.hi != 0 && (!known || !permitted || p.null))
                    error(pointer, write && (!known || !p.writable) ? msg::unsafe_write_range : msg::unsafe_read_range);

                // Preserve a proven allocation and its offset. If a new permission
                // covers only a prefix, never apply it to the remainder.
                if (legacy || !p.bounded || !permitted) {
                    const bool existing = p.bounded;
                    p.readable = read || (existing && p.readable);
                    p.writable = write || (existing && p.writable);
                    p.length = limit.range.lo == limit.range.hi ? limit.range.lo : number_type(-1);
                    p.count = length;
                    p.rebased |= p.offset != interval{ 0, 0 };
                    p.origin.reset();
                    p.trailing_bytes = 0;
                    if (const auto id = name(pointer); id != none) {
                        const auto* param = std::get_if<parameter_symbol>(&source.symbols[id].value);
                        if (param && !param->by_address()) p.origin = { evaluation_result::pointer_origin::kind::parameter, id };
                    }
                    p.offset = { 0, 0 };
                    p.bounded = true;
                    p.inside = false;
                } else if (length != none && p.offset == interval{ 0, 0 } && p.length >= 0) {
                    p.count = length;
                }
                if (limit.range.lo > 0) {
                    p.nonnull = true;
                    if (p.path.empty())
                        p.alignment = std::max<std::uint64_t>(p.alignment, context.declarations.layout_of(pointee(type(pointer))).alignment);
                }
                return result;
            }

            void set_ownership(state& values, key id, ownership access, key acquisition = none) const {
                if (id == none) return;
                auto value = get(values, id);
                if (value.resource == none) value.resource = id;
                const auto resource = value.resource;
                values[id] = std::move(value);
                for (auto& [other, alias] : values) {
                    if (alias.resource != resource) continue;
                    alias.access = access;
                    alias.acquired_at = acquisition;
                }
            }

            void require_ownership(const state& values, node_id node, node_id argument, const fact& captured, bool safety) {
                const auto id = name(argument);
                if (id == none || scope(id) == none) {
                    if (!safety || !tree[node].unsafe_context) error(argument, msg::ownership_required);
                    return;
                }
                const auto value = get(values, id);
                if (value.resource != captured.resource) {
                    if (!safety || !tree[node].unsafe_context) error(argument, msg::ownership_required);
                    return;
                }
                if (value.access == ownership::held) return;
                if (value.access == ownership::released) return error(argument, msg::ownership_released);
                if (safety && tree[node].unsafe_context) return;
                if (safety && collecting && diagnosing && current_function && value.access == ownership::unknown &&
                    value.resource != none && context.function_syntax(*current_function).unsafe_call) {
                    const auto& fn = std::get<function_symbol>(context[*current_function].value);
                    const auto it = std::ranges::find(fn.parameters, value.resource, &symbol_id::index);
                    if (it != fn.parameters.end()) {
                        const auto i = key(it - fn.parameters.begin());
                        if (!std::ranges::contains(collecting->owned_parameters, i)) collecting->owned_parameters.push_back(i);
                    }
                }
                error(argument, msg::ownership_required);
            }

            bool check_resource(node_id node, const fact& receiver, key index) {
                const auto& requirement = detail::resource_states[index];
                if (!requirement.prerequisite.empty() && !check_resource(node, receiver, detail::resource_index(requirement.prerequisite))) return false;
                const auto event = receiver.unavailable[index];
                if (event.call == none) return true;
                if (resource_warnings.emplace(node.index, event.call).second) {
                    binding_diagnostic warning{ tree[node].span, language(event.confirmed ? requirement.unavailable : requirement.pending), diagnostic_severity::warning };
                    warning.notes.push_back({ tree.nodes[event.call].span, language(requirement.change) });
                    warning.detail = binding_diagnostic::unavailable_resource{node, {event.call}, requirement.code, requirement.guard};
                    diagnostics.push_back(std::move(warning));
                }
                return false;
            }

            void apply_resource(state& values, node_id node, resource_effect effect, const fact& receiver, fact& result) {
                if (effect.action == resource_action::none || effect.action == resource_action::probe || receiver.resource == none) return;
                if (diagnosing && !collecting) check_resource(node, receiver, effect.state);
                if (effect.action != resource_action::close_on_zero) return;
                result.resource_status = node.index;
                for (auto& [id, alias] : values) {
                    if (alias.resource != receiver.resource) continue;
                    auto& event = alias.unavailable[effect.state];
                    if (!event.confirmed) event = {node.index, false};
                }
            }

            void apply_ownership(state& values, const call_expression& call, const function_contracts& contracts,
                                 std::span<const fact> captured) {
                // Postconditions apply only on normal return, after all arguments
                // have been evaluated. A release also invalidates copied handles.
                for (const auto& clause : contracts.ownership) {
                    if (clause.effect != ownership_effect::acquire && clause.effect != ownership_effect::release) continue;
                    const auto argument = call.arguments[clause.parameter];
                    const auto id = name(argument);
                    if (id == none || scope(id) == none || layout.exposed.contains(id) ||
                        get(values, id).resource != captured[clause.parameter].resource) {
                        if (clause.effect == ownership_effect::release)
                            for (auto& [other, value] : values)
                                if (value.access == ownership::held) value.access = ownership::unknown;
                        continue;
                    }
                    const auto before = get(values, id).access;
                    const bool acquire = clause.effect == ownership_effect::acquire;
                    if (acquire && (before == ownership::held || before == ownership::mixed)) error(argument, msg::ownership_held);
                    set_ownership(values, id, acquire ? ownership::held : ownership::released, acquire ? argument.index : none);
                }
            }

            void assume(state& values, node_id condition, bool trusted) {
                if (const auto test = ownership_assumption(tree.nodes, condition)) {
                    const auto id = name(test->resource);
                    if (id == none || scope(id) == none || layout.exposed.contains(id) ||
                        (!is_enum_type(symbol_type(id)) && !is_pointer(symbol_type(id))))
                        return error(condition, msg::invalid_resource_contract);
                    const auto access = test->held ? ownership::held : ownership::released;
                    if (!trusted && get(values, id).access != access) return error(condition, msg::unsafe_ownership);
                    set_ownership(values, id, access);
                    return;
                }
                // Only positive conjunctions establish every constituent fact.
                // Process them in order so a guard can prove a later extent.
                std::vector<node_id> terms{ condition };
                while (!terms.empty()) {
                    const auto node = ungroup(terms.back());
                    terms.pop_back();
                    const auto& syntax = tree[node].value;
                    if (const auto* op = std::get_if<binary_expression>(&syntax); op && op->operation == double_ampersand) {
                        terms.push_back(op->right);
                        terms.push_back(op->left);
                        continue;
                    }
                    const auto* call = std::get_if<call_expression>(&syntax);
                    if (call && memory_predicate(call->instruction)) {
                        const auto id = name(call->arguments.front());
                        if (id == none) {
                            error(node, msg::predicate_operands);
                            continue;
                        }
                        if (call->instruction == instruction_kind::aligned) {
                            auto value = get(values, id);
                            const auto bytes = std::get<sized_integer>(bound(call->arguments.back()).converted_constant()).low_bits();
                            if (bytes && value.ptr.literal_address && *value.ptr.literal_address % bytes) error(node, msg::misaligned_address);
                            else if (!trusted && !value.ptr.null && value.ptr.alignment < bytes) error(node, msg::unsafe_alignment);
                            value.ptr.alignment = std::max(bytes, value.ptr.alignment);
                            values[id] = value;
                        } else {
                            values[id] = assume_range(values, node, *call, trusted);
                        }
                        continue;
                    }
                    if (trusted && collecting && diagnosing && current_function &&
                        context.function_syntax(*current_function).unsafe_call) {
                        const auto* op = std::get_if<binary_expression>(&syntax);
                        if (op && negated(op->operation) && is_integer(bound(op->left).converted_type()) &&
                            is_integer(bound(op->right).converted_type())) {
                            const auto left = entry_operand(read(values, ungroup(op->left)));
                            const auto right = entry_operand(read(values, ungroup(op->right)));
                            if (left && right && *left != *right &&
                                (std::holds_alternative<key>(*left) || std::holds_alternative<key>(*right)))
                                assumed_comparisons.insert_or_assign(node.index, comparison_contract{
                                    false, *left, op->operation, *right, tree[node].span, path_guard(values), false, true });
                        }
                    }
                    const auto test = evaluate(values, node);
                    if (test.range.hi == 0) error(node, msg::invalid_assumption);
                    else if (!trusted && test.range != interval{ 1, 1 }) error(node, msg::unsafe_assumption);
                    refine(values, node, true);
                }
                for (const auto& [id, value] : values)
                    if (value.range.lo > value.range.hi) error(condition, msg::invalid_assumption);
            }

            // A view receiver borrows the caller's fixed array in place. Its
            // lifetime follows both direct spans and aggregates containing them.
            // Ordinary parameters and local arrays keep their own scope.
            key indexed_lifetime(node_id node, const address& owner) const {
                if (!current_function || owner.root == none || name(node) != owner.root || !context.function_syntax(*current_function).has_receiver())
                    return owner.lifetime;
                const auto& params = std::get<function_symbol>(context[*current_function].value).parameters;
                if (params.empty() || params.front().index != owner.root) return owner.lifetime;
                const auto& param = std::get<parameter_symbol>(context[params.front()].value);
                return param.borrow == borrow_kind::view && is_fixed_array(param.type) ? caller_span : owner.lifetime;
            }

            key handle_view_lifetime(node_id node) const {
                const auto id = detail::span_storage_owner(context, file, node);
                if (!id) return pinned_handle;
                if (const auto* param = std::get_if<parameter_symbol>(&context[*id].value))
                    return param->borrow == borrow_kind::mut && !param->borrowed_handle() ? pinned_handle : caller_span;
                const auto* var = std::get_if<variable_symbol>(&context[*id].value);
                const auto lifetime = id->file_index == source.scope.file_index ? scope(id->index) : none;
                if (!var || (!var->read_only && (var->reassigned || lifetime == none))) return pinned_handle;
                return lifetime;
            }

            fact span_value(state& values, node_id node, const call_expression& call, type_symbol pointer, bool slice) {
                const auto source = call.arguments.front();
                const bool array = call.instruction == instruction_kind::span_array;
                fact storage;
                if (array && is_array_type(type(source))) {
                    storage = evaluate(values, source);
                    fact result{ storage.range };
                    storage.ptr.lifetime = handle_view_lifetime(source);
                    storage.ptr.cv = qualifiers(pointer);
                    storage.ptr.writable = !points_to_const(pointer);
                    storage.ptr.bounded = true;
                    storage.ptr.length = storage.range.lo == storage.range.hi ? storage.range.lo : number_type(-1);
                    store_field(result, { 0 }, pointer, storage);
                    return result;
                }
                if (array) {
                    storage.ptr = place(values, source);
                    storage.ptr.lifetime = indexed_lifetime(source, storage.ptr);
                } else storage = evaluate(values, source);
                if (call.instruction == instruction_kind::text_as_bytes) {
                    const auto width = stride(text_unit(type(source)));
                    fact result{ { storage.range.lo * width, storage.range.hi * width } };
                    storage.ptr.writable = false;
                    storage.ptr.cv = qualifiers(pointer);
                    storage.ptr.length = result.range.lo == result.range.hi ? result.range.lo : number_type(-1);
                    store_field(result, { 0 }, pointer, storage);
                    return result;
                }
                if (slice) {
                    auto offset = evaluate(values, call.arguments[call.parameter_at(1)]).range;
                    auto count = evaluate(values, call.arguments[call.parameter_at(2)]).range;
                    if (call.parameter_at(1) == 2) std::swap(offset, count);
                    if (offset.lo + count.lo > storage.range.hi) error(node, msg::invalid_address);
                    // A slice cannot reuse a proof about the old starting address.
                    storage.links.clear();
                    storage.range = count;
                    storage.span_extent = none;
                    return storage;
                }
                const auto count = array ? constant(fixed_length(type(source))) : evaluate(values, call.arguments.back());
                const auto& p = storage.ptr;
                if (count.range.hi != 0) {
                    if (!p.readable || (!points_to_const(pointer) && !p.writable)) error(node, msg::range_permission);
                    if (p.null || (p.length >= 0 && p.offset.lo + count.range.lo > p.length)) error(node, msg::invalid_address);
                    if (!array && !p.null && (p.bounded || p.literal_address)) check_pointer_access(node, p, pointer, tree[node].unsafe_context);
                    if (!array && !covers(values, p, count, name(call.arguments.back())) && !tree[node].unsafe_context)
                        error(node, msg::unproven_index);
                }
                fact result{ count.range };
                result.span_extent = count.origin;
                store_field(result, { 0 }, pointer, storage);
                return result;
            }

            void release_allocation(state& values, node_id node, const call_expression& call, std::span<const fact> inputs, std::pair<key, key> release) {
                const auto [pointer_arg, count_arg] = release;
                const auto pointer = call.arguments[pointer_arg];
                const auto count = call.arguments[count_arg];
                const auto range = inputs[count_arg].range;
                if (inputs[pointer_arg].ptr.null && range == interval{ 0, 0 }) return;
                const auto id = name(pointer);
                const auto it = values.find(id);
                if (it == values.end() || !it->second.storage) {
                    if (!tree[node].unsafe_context) error(pointer, msg::unsafe_release);
                    // An unsafe release through a known copy also ends the
                    // original binding's lifetime.
                    const auto owner = values.find(inputs[pointer_arg].resource);
                    if (owner != values.end() && owner->second.storage) {
                        if (!owner->second.storage->live) error(pointer, msg::ownership_released);
                        owner->second.storage->live = false;
                    }
                    return;
                }
                auto& storage = *it->second.storage;
                if (storage.length == 0 && range == interval{ 0, 0 }) return;
                if (storage.requires_nonnull && !it->second.ptr.nonnull && !tree[node].unsafe_context)
                    return error(pointer, msg::unsafe_release);
                if (!storage.live) return error(pointer, msg::ownership_released);
                const bool same_count = storage.count != none && storage.count == name(count);
                const bool exact = storage.length && range.lo == *storage.length && range.hi == *storage.length;
                const bool mismatch = storage.length && (range.hi < *storage.length || range.lo > *storage.length);
                if (mismatch || (!same_count && !exact && !tree[node].unsafe_context))
                    error(count, msg::allocation_count);
                storage.live = false;
            }

            fact iterate(state& values, node_id node, const call_expression& call) {
                const auto item = call.arguments.front();
                const auto body = call.arguments.back();
                const auto id = file.symbol_for(item)->index;
                evaluate(values, std::get<variable_declaration>(tree[item].value).initializer);
                // A capture may change on each visit. Widen the loop header,
                // retaining the empty sequence as a possible path.
                const bool report = std::exchange(diagnosing, false);
                auto visit = [&] {
                    auto iteration = values;
                    iteration[id] = fact{ domain(symbol_type(id)) };
                    const auto output = evaluate(iteration, body);
                    if (output.ptr.lifetime != none && type(node) != type_symbol::void_type)
                        error(body, msg::address_escape);
                    iteration.erase(id);
                    return iteration;
                };
                while (propagate(values, visit(), true)) {}
                diagnosing = report;
                if (report) visit();
                return read(values, node);
            }

            std::optional<std::string_view> c_literal(node_id argument) const {
                const auto* literal = std::get_if<literal_expression>(&tree[ungroup(argument)].value);
                if (!literal || !literal->c_string || literal->string_width != 8) return {};
                const auto& bytes = std::get<std::string>(literal->value);
                // The parser appends the terminating byte to every C literal.
                return std::string_view(bytes).substr(0, bytes.size() - 1);
            }

            const variable_symbol* local_storage(const address& p) const {
                if (p.root == none || scope(p.root) == none || !p.path.empty() || p.rebased ||
                    p.null || !p.nonnull || !p.bounded) return nullptr;
                return std::get_if<variable_symbol>(&source.symbols[p.root].value);
            }

            bool output_slot(const address& p, symbol_id parameter) const {
                const auto* local = local_storage(p);
                if (!local || local->read_only || !local->type || !p.writable || p.offset != interval{0, 0}) return false;
                const auto pointer = std::get<parameter_symbol>(context[parameter].value).type;
                return is_pointer(pointer) && !points_to_const(pointer) && pointee(pointer) == *local->type &&
                       p.length == 1 && p.alignment >= context.declarations.layout_of(*local->type).alignment;
            }

            bool byte_buffer(node_id argument, const address& p, const fact& count, bool writing) const {
                if (count.range.lo < 0) return false;
                if (!writing) {
                    if (auto text = c_literal(argument)) return count.range.hi <= text->size() + 1;
                }
                const auto* local = local_storage(p);
                if (!local || !local->type || !is_fixed_array(*local->type) ||
                    integer_width(fixed_element(*local->type)) != 8) return false;
                if (writing ? (local->read_only || !p.writable) : !p.readable) return false;
                const auto end = p.offset.hi + count.range.hi;
                return p.offset.lo >= 0 && end <= p.length && end <= fixed_length(*local->type);
            }

            // Only discharge the unsafe requirement of this direct call.
            // Arguments, including casts and nested calls, are checked normally.
            void check_foreign_call(node_id node, symbol_id target, const call_expression& call, std::span<const fact> inputs) {
                if (!diagnosing || collecting) return;
                const auto& api = context.c_calls;
                const auto& declaration = context.function_syntax(target);
                if (!declaration.external()) return error(node, msg::unsafe_call_contract);
                if (target.file_index != api.file_index) return error(node, msg::unsafe_foreign_access);
                const auto found = api.declarations.find(declaration.name.offset);
                if (found == api.declarations.end()) return error(node, msg::unsafe_foreign_access);
                const auto& parameters = std::get<function_symbol>(context[target].value).parameters;
                const auto& checks = found->second;
                if (checks.size() != parameters.size() || inputs.size() < checks.size() || call.arguments.size() < checks.size())
                    return error(node, msg::unsafe_foreign_access);
                for (std::size_t i = 0; i < checks.size(); ++i) {
                    const auto& pointer = inputs[i].ptr;
                    switch (checks[i]) {
                        case c_argument_check::value: continue;
                        case c_argument_check::count:
                            if (i && (checks[i - 1] == c_argument_check::readable_bytes || checks[i - 1] == c_argument_check::writable_bytes)) continue;
                            break;
                        case c_argument_check::literal:
                            if (c_literal(call.arguments[i])) continue;
                            break;
                        case c_argument_check::format: {
                            const auto format = c_literal(call.arguments[i]);
                            if (!format || i + 1 != checks.size()) break;
                            std::vector<printf_argument> arguments;
                            for (const auto arg : std::span(call.arguments).subspan(i + 1))
                                arguments.push_back({type(arg), c_literal(arg).has_value()});
                            const auto result = check_printf(*format, arguments, api);
                            if (result == printf_check::valid) continue;
                            if (result == printf_check::mismatch) return error(node, msg::ffi_printf_mismatch);
                            break;
                        }
                        case c_argument_check::optional_output:
                            if (pointer.null) continue;
                            [[fallthrough]];
                        case c_argument_check::output:
                            if (output_slot(pointer, parameters[i])) continue;
                            break;
                        case c_argument_check::null_pointer:
                            if (pointer.null) continue;
                            break;
                        case c_argument_check::readable_bytes:
                        case c_argument_check::writable_bytes:
                            if (i + 1 < checks.size() && checks[i + 1] == c_argument_check::count &&
                                byte_buffer(call.arguments[i], pointer, inputs[i + 1], checks[i] == c_argument_check::writable_bytes)) continue;
                            break;
                    }
                    return error(node, msg::unsafe_foreign_access);
                }
            }

            // Match the resolved body, not a spelling such as "take_if".
            // A single direct invocation cannot retain or reuse the callback.
            void observe_forwarder(symbol_id target, const call_expression& call, const fact& input, fact& result) {
                const auto argument = ungroup(call.arguments[1]);
                const auto* lambda = std::get_if<lambda_expression>(&tree[argument].value);
                if (!lambda) return;
                const auto closure = source.closures.find(argument.index);
                if (closure == source.closures.end()) return;
                const auto& callback = std::get<function_symbol>(context[closure->second.function].value);
                const auto& fn = std::get<function_symbol>(context[target].value);
                const auto* body = context.function_syntax(target).body();
                if (!body || callback.parameters.size() != 1 || fn.parameters.size() != 2) return;
                const auto& receiver = std::get<parameter_symbol>(context[fn.parameters.front()].value);
                const auto& parameter = std::get<parameter_symbol>(context[callback.parameters.front()].value);
                if (receiver.reference || parameter.reference || receiver.borrow != borrow_kind::none || parameter.borrow != borrow_kind::none) return;
                const auto value_type = receiver.type;
                if (!is_integer(value_type) || integer_width(value_type) > 64 || type(call.arguments.front()) != value_type ||
                    parameter.type != value_type) return;
                const auto& unit = context.files[target.file_index];
                const auto& syntax = unit.syntax.tree;
                const auto* block = std::get_if<block_statement>(&syntax[*body].value);
                if (!block || block->statements.empty() || block->statements.size() > 2) return;
                const auto& first = syntax[block->statements.front()].value;
                const auto* branch = std::get_if<if_statement>(&first);
                auto returned = [&](node_id site) -> std::optional<node_id> {
                    if (const auto* ret = std::get_if<return_statement>(&syntax[site].value)) return ret->expression;
                    return {};
                };
                auto invocation = returned(block->statements.front());
                if (branch) invocation = branch->condition;
                else if (const auto* expr = std::get_if<expression_statement>(&first)) invocation = expr->expression;
                if (!invocation) return;
                while (const auto* group = std::get_if<parenthesized_expression>(&syntax[*invocation].value)) invocation = group->expression;
                const auto* invoke = std::get_if<call_expression>(&syntax[*invocation].value);
                const auto binding = unit.indirect_calls.find(invocation->index);
                if (!invoke || invoke->arguments.size() != 1 || binding == unit.indirect_calls.end() ||
                    binding->second.binding != fn.parameters[1]) return;
                auto forwards = [&](node_id value) {
                    return std::holds_alternative<name_expression>(syntax[value].value) && unit.symbol_for(value) == fn.parameters[0];
                };
                if (!forwards(invoke->arguments[0])) return;
                const auto last = returned(block->statements.back());
                if (block->statements.size() == 2 && (!last || (!forwards(*last) && !std::holds_alternative<null_expression>(syntax[*last].value)))) return;
                if (branch && (branch->else_branch || block->statements.size() != 2)) return;
                if (observations && diagnosing && context.trace_evaluation && input.range != domain(value_type) &&
                    contains(domain(value_type), input.range) && input.range.lo <= input.range.hi) {
                    observations->callback_inputs[lambda->declaration.index] = input.range;
                }
                if (!branch || !is_optional(fn.return_type) || element_type(fn.return_type) != value_type) return;
                const auto yes = returned(branch->then_branch);
                if (!yes) return;
                const bool keep = forwards(*yes) && std::holds_alternative<null_expression>(syntax[*last].value);
                if (!keep && !(forwards(*last) && std::holds_alternative<null_expression>(syntax[*yes].value))) return;

                // Only a present payload has passed the predicate. Never infer
                // presence or constrain the original variable on the null path.
                const auto* test = std::get_if<block_statement>(&tree[lambda->body].value);
                if (!test || test->statements.size() != 1) return;
                const auto* ret = std::get_if<return_statement>(&tree[test->statements.front()].value);
                if (!ret || !ret->expression) return;
                const auto* cmp = std::get_if<binary_expression>(&tree[ungroup(*ret->expression)].value);
                if (!cmp || !negated(cmp->operation) || file.symbol_for(ungroup(*ret->expression))) return;
                auto op = keep ? cmp->operation : *negated(cmp->operation);
                auto lhs = ungroup(cmp->left), rhs = ungroup(cmp->right);
                if (file.symbol_for(rhs) == callback.parameters.front()) {
                    std::swap(lhs, rhs);
                    op = reversed(op);
                }
                if (!std::holds_alternative<name_expression>(tree[lhs].value) || file.symbol_for(lhs) != callback.parameters.front() ||
                    type(lhs) != value_type || type(rhs) != value_type || bound(lhs).converted_type() != value_type ||
                    bound(rhs).converted_type() != value_type) return;
                const auto limit = constant_fact(bound(rhs).constant, value_type);
                if (!limit || limit->range.lo != limit->range.hi) return;
                fact payload{ input.range };
                restrict_value(payload, op, *limit);
                if (payload.range.lo <= payload.range.hi) restrict_value(result, double_equals, fact{payload.range});
            }

            fact invoke(state& values, node_id node, const call_expression& call, std::span<const fact> outer = {},
                        const fact* captured_left = nullptr, const fact* captured_right = nullptr) {
                if (iteration_instruction(call.instruction)) return iterate(values, node, call);
                if (call.instruction == instruction_kind::array_construct) {
                    auto count = evaluate(values, call.arguments.front()).range;
                    count.lo = std::max(number_type(0), count.lo);
                    return sized_value(count);
                }
                if (const auto it = source.indirect_calls.find(node.index); it != source.indirect_calls.end()) {
                    // A native signature carries no bounds, ownership or alias
                    // promises. Read the callee first, then each argument once.
                    const auto& callee = it->second;
                    const auto callable = context.declarations.callable_type(callee.type);
                    if (callable == type_symbol::error) return {};
                    const auto& signature = context.declarations.signature(callable);
                    const bool raw_receiver = callee.field && is_struct_pointer(type(call.arguments.front()));
                    const bool unsafe = raw_receiver || is_pointer(signature.result) || std::ranges::any_of(signature.parameters, is_pointer);
                    for (const auto arg : call.arguments) {
                        const auto input = evaluate(values, arg);
                        if (raw_receiver && arg.index == call.arguments.front().index && input.ptr.null)
                            error(arg, msg::invalid_address);
                    }
                    if (unsafe && !tree[node].unsafe_context) error(node, msg::unsafe_indirect_access);
                    invalidate_aliases(values);
                    return read(values, node);
                }
                if (const auto pointer = context.declarations.span_pointer(type(node)); pointer != type_symbol::error && !call.arguments.empty()) {
                    const auto id = file.symbol_for(node);
                    const bool slice = id && call.arguments.size() == 3 && detail::operation(context, *id, "storage_operation") == "slice";
                    if (!id || slice) return span_value(values, node, call, pointer, slice);
                }
                if (text_instruction(call.instruction) && !call.arguments.empty()) {
                    auto input = evaluate(values, call.arguments.front());
                    if (call.instruction == instruction_kind::text_construct && is_pointer(type(call.arguments.front()))) {
                        const auto count = call.arguments.back();
                        const auto size = evaluate(values, count).range;
                        const auto& p = input.ptr;
                        if (p.null && size.lo > 0) error(count, msg::invalid_address);
                        if (p.bounded && p.length >= 0 && p.offset.lo + size.lo > p.length) error(count, msg::invalid_address);
                        return sized_value(size);
                    }
                    if (call.instruction == instruction_kind::text_construct && is_fixed_array(type(call.arguments.front()))) {
                        const auto count = fixed_length(type(call.arguments.front()));
                        return sized_value({ count, count });
                    }
                    if (call.instruction == instruction_kind::text_construct || call.instruction == instruction_kind::text_units)
                        return input;
                    if (call.instruction == instruction_kind::text_size) return length_of(input);
                    if (call.instruction == instruction_kind::text_empty) {
                        if (input.range.lo > 0) return constant(0);
                        if (input.range.hi == 0) return constant(1);
                    }
                    if (call.instruction == instruction_kind::text_slice) {
                        auto begin = evaluate(values, call.arguments[call.parameter_at(1)]);
                        auto end = evaluate(values, call.arguments[call.parameter_at(2)]);
                        if (call.parameter_at(1) == 2) std::swap(begin, end);
                        const auto first = begin.range;
                        if (first == interval{ 0, 0 } && proves(end, double_equals, input)) return input;
                        auto length = sum(end.range, first, true);
                        length.lo = std::max(number_type(0), length.lo);
                        length.hi = std::min(input.range.hi, length.hi);
                        if (length.hi < length.lo) return read(values, node);
                        auto result = sized_value(length);
                        constrain_length(result, input, false);
                        return result;
                    }
                    if (call.instruction == instruction_kind::text_boundary) evaluate(values, call.arguments[1]);
                    return read(values, node);
                }
                if (call.instruction == instruction_kind::object_address) {
                    fact result;
                    result.ptr = object_address(values, call.arguments.front());
                    result.ptr.writable = false;
                    result.ptr.cv = 1;
                    result.ptr.bounded = false;
                    result.ptr.length = -1;
                    return result;
                }
                if (call.instruction == instruction_kind::assume) {
                    assume(values, call.arguments.front(), tree[node].unsafe_context);
                    return {};
                }
                if (call.instruction == instruction_kind::assume_bounds)
                    return assume_range(values, node, call, tree[node].unsafe_context);
                if (call.instruction == instruction_kind::fault_transfer || call.instruction == instruction_kind::native_syscall) {
                    for (auto arg : call.arguments) evaluate(values, arg);
                    invalidate_aliases(values);
                    return read(values, node);
                }
                if (atomic_instruction(call.instruction)) {
                    const auto pointer = call.arguments.front();
                    const auto p = dereference(values, node, evaluate(values, pointer).ptr, type(pointer));
                    const bool write = call.instruction != instruction_kind::atomic_load;
                    if ((write && !p.writable) || (call.instruction != instruction_kind::atomic_store && !p.readable))
                        error(pointer, msg::range_permission);
                    for (auto arg : std::span(call.arguments).subspan(1)) evaluate(values, arg);
                    if (write) {
                        if (p.root != none) forget(values, p.root);
                        else invalidate_aliases(values);
                    }
                    return read(values, node);
                }
                if (call.instruction == instruction_kind::exchange_acquire || call.instruction == instruction_kind::store_release) {
                    const auto pointer = call.arguments.front();
                    const auto p = dereference(values, node, evaluate(values, pointer).ptr, type(pointer));
                    if (!p.writable || (call.instruction == instruction_kind::exchange_acquire && !p.readable))
                        error(pointer, msg::range_permission);
                    if (!tree[node].unsafe_context && p.bounded && p.alignment < 4)
                        error(pointer, msg::unsafe_atomic_alignment);
                    evaluate(values, call.arguments.back());
                    if (p.root != none) forget(values, p.root);
                    else invalidate_aliases(values);
                    return read(values, node);
                }
                const auto target = file.symbol_for(node);
                if (!target || source.instruction_calls.contains(node.index) || !std::holds_alternative<function_symbol>(context[*target].value)) {
                    auto result = read(values, node);
                    for (key i = 0; i < call.arguments.size(); ++i) {
                        const auto arg = call.arguments[i];
                        auto value = evaluate(values, arg);
                        if (call.assemble_fields) initialize_array_field(arg, value);
                        if (!target && is_struct_type(type(node)) && !context.declarations.erased(type(node))) {
                            const auto& fields = context.declarations.native_definition(type(node)).fields;
                            if (call.copy_construction) result = value;
                            else if (i < fields.size()) store_field(result, { i }, fields[i].second, value);
                        } else if (is_class_type(type(node)) && value.ptr.lifetime != none) error(arg, msg::address_escape);
                    }
                    return result;
                }
                const auto& function = context.function_syntax(*target);
                const auto& signature = std::get<function_symbol>(context[*target].value);
                const bool variadic = signature.c_variadic;
                if (signature.parameters.size() != call.arguments.size() &&
                    (!variadic || signature.parameters.size() > call.arguments.size())) return read(values, node);
                bool unsafe = variadic || function.unsafe_call || (function.external() && is_pointer(signature.return_type));
                const auto conditions = conditions_for(*target);
                std::vector<fact> inputs(call.arguments.size());
                const bool returns_span = detail::span_view(context.declarations, signature.return_type);
                const bool array_view = returns_span && function.has_receiver() && !signature.parameters.empty() &&
                    is_fixed_array(std::get<parameter_symbol>(context[signature.parameters.front()].value).type);
                // A temporary receiver cannot lend storage beyond this expression.
                key receiver_lifetime = array_view ? 0 : none;
                std::vector<std::pair<address, borrow_kind>> arguments;
                for (key step = 0; step < call.arguments.size(); ++step) {
                    const auto i = call.parameter_at(step);
                    const auto arg = call.arguments[i];
                    if (i >= signature.parameters.size()) {
                        inputs[i] = evaluate(values, arg);
                        if (is_pointer(type(arg))) arguments.emplace_back(inputs[i].ptr, borrow_kind::none);
                        continue;
                    }
                    const auto& param = std::get<parameter_symbol>(context[signature.parameters[i]].value);
                    if (function.external() && is_pointer(param.type)) unsafe = true;
                    if (param.borrow == borrow_kind::none || param.borrowed_handle()) {
                        const auto copy = tree.copied_argument(arg);
                        const auto* evaluator = tree.default_call(call, i);
                        const auto value = captured_left && i == 0 ? *captured_left : captured_right && i == 1 ? *captured_right :
                            copy ? (outer.empty() ? inputs[*copy] : outer[*copy]) :
                            evaluator ? invoke(values, arg, *evaluator, inputs) : evaluate(values, arg);
                        check_range(context[signature.parameters[i]], value, arg, tree[node].checked_prefix && !copy && !evaluator);
                        if (value.ptr.lifetime != none && stored_class_argument(function, signature, i) && detail::span_view(context.declarations, param.type))
                            error(arg, msg::address_escape);
                        inputs[i] = value;
                        if (const auto id = name(arg); id != none && scope(id) != none)
                            if (const auto at = values.find(id); at != values.end()) inputs[i].resource = at->second.resource;
                        if (param.by_address()) {
                            // The native calling convention accesses named records in place.
                            // A computed argument lives in its own temporary for the call.
                            if (!copy && !evaluator && file.borrow_in_place(arg))
                                arguments.emplace_back(place(values, arg), borrow_kind::view);
                        } else if (is_struct_type(param.type) && value.ptr.lifetime != none && !unsafe && !detail::span_view(context.declarations, param.type)) error(arg, msg::address_escape);
                        if (is_pointer(param.type)) {
                            if (value.ptr.lifetime != none && !unsafe && !view_pack_argument(function, i)) error(arg, msg::address_escape);
                            // Pointer payloads are compared or stored as bits. The
                            // operation never accesses the pointed-to object.
                            if (!signature.atomic_receiver) arguments.emplace_back(value.ptr, borrow_kind::none);
                        }
                        continue;
                    }
                    if (const auto* input = file.expression_for(arg); input && input->constructs_wrapper()) {
                        evaluate(values, arg);
                        continue;
                    }
                    // A named compile-time receiver has no runtime storage. Materialize
                    // it for the method call just as for a parenthesized constant.
                    const auto* bound = file.expression_for(arg);
                    const bool constant_receiver = i == 0 && call.method && function.has_receiver() &&
                        bound && is_struct_type(bound->type) && !std::holds_alternative<std::monostate>(bound->constant) &&
                        std::holds_alternative<name_expression>(tree[arg].value) && !has_storage_root(name(arg));
                    // A projection of a temporary record refers to a materialized
                    // owner. A field reached through a handle keeps its source.
                    const bool temporary = bound && (!bound->designates_storage() ||
                        (bound->source_category() == value_category::projection && !from_reference(arg)));
                    if (constant_receiver || (bound &&
                        (temporary || (param.borrow == borrow_kind::view && std::holds_alternative<literal_expression>(tree[arg].value))) &&
                        !std::holds_alternative<name_expression>(tree[arg].value) && !std::holds_alternative<qualified_name_expression>(tree[arg].value))) {
                        inputs[i] = evaluate(values, arg);
                        // A temporary adapter occupies fresh storage, but the references
                        // it carries still depend on their source through the outer call.
                        if (param.borrow == borrow_kind::mut && !param.reference && is_struct_type(bound->type) &&
                            context.declarations.contains_reference(bound->type)) {
                            if (const auto* factory = std::get_if<call_expression>(&tree[arg].value)) {
                                for (const auto input : factory->arguments) {
                                    if (tree[input].ref_prefix)
                                        arguments.emplace_back(place(values, tree.argument_source(input)), borrow_kind::mut);
                                }
                            }
                        }
                        continue;
                    }
                    auto p = place(values, tree.argument_source(arg));
                    if (i == 0 && array_view) receiver_lifetime = indexed_lifetime(tree.argument_source(arg), p);
                    if (returns_span && detail::span_view(context.declarations, param.type))
                        inputs[i] = load_place(values, arg, p);
                    if (!p.readable || (param.borrow == borrow_kind::mut && !p.writable)) error(arg, msg::range_permission);
                    // The stateless allocator has no receiver bytes that can
                    // overlap the storage being released.
                    if (i == 0 && signature.allocation != allocation_effect::none && param.borrow == borrow_kind::view) continue;
                    if (!has_storage_root(p.root) && !from_reference(arg)) error(arg, msg::invalid_borrow);
                    if (is_fixed_array(param.type)) p.offset.hi = fixed_length(param.type) - 1;
                    arguments.emplace_back(p, param.borrow);
                }
                for (const auto& clause : function.contracts.ownership) {
                    if (clause.effect == ownership_effect::require || clause.effect == ownership_effect::unsafe_require)
                        require_ownership(values, node, call.arguments[clause.parameter], inputs[clause.parameter],
                                          clause.effect == ownership_effect::unsafe_require);
                }
                const auto& effects = contracts_of(signature);
                for (auto i : effects.owned_parameters)
                    require_ownership(values, node, call.arguments[i], inputs[i], true);
                const auto allocation = allocation_at_call(context, *target, [&](key i) { return exact_size(inputs[i].range); });
                if (allocation.release) release_allocation(values, node, call, inputs, *allocation.release);
                if (unsafe && signature.allocation != allocation_effect::deallocate) {
                    // A named fallback forwards the exact arguments already checked
                    // at the import site. Additional contracts still apply below.
                    const bool forwarded = call.forward_import && function.external() && current_function &&
                        !context.function_syntax(*current_function).contracts.declares_safety();
                    if ((variadic || (!function.contracts.declares_safety() && !effects.checked_call)) && !tree[node].unsafe_context && !forwarded)
                        check_foreign_call(node, *target, call, inputs);
                    check_memory_call(values, node, call, signature, inputs,
                                      effects.memory.empty() ? function.contracts.memory : effects.memory);
                }
                for (key i = 0; i < arguments.size(); ++i) {
                    const auto& [a, kind] = arguments[i];
                    if (kind == borrow_kind::none) continue;
                    const auto loan = loan_range(a, kind);
                    for (key j = 0; j < arguments.size(); ++j) {
                        const auto& [b, other] = arguments[j];
                        if (i == j || (kind == borrow_kind::view && other == borrow_kind::view)) continue;
                        const auto candidate = loan_range(b, other);
                        if (separate(loan, candidate)) continue;
                        // An unsafe callee can require the caller to establish
                        // separation for an untracked raw pointer. Keep checking
                        // known origins, scoped pointers and pairs of references.
                        if (other == borrow_kind::none && function.unsafe_call && tree[node].unsafe_context &&
                            b.root == none && b.lifetime == none && !b.origin) continue;
                        error(node, overlap(loan, candidate) ? msg::borrow_conflict : msg::borrow_overlap);
                    }
                    if (a.root != none && (kind == borrow_kind::mut || context.declarations.has_mutable_fields(symbol_type(a.root))))
                        forget(values, a.root);
                }
                invalidate_aliases(values);
                if (!signature.is_noexcept() || !source.checks_for(node).empty()) record_exception(values);
                apply_ownership(values, call, function.contracts, inputs);
                auto result = read(values, node);
                if (!effects.returned_constants.empty() && result.range.lo != result.range.hi)
                    result.constants = effects.returned_constants;
                if (!inputs.empty()) apply_resource(values, node, signature.resource, inputs.front(), result);
                if (allocation.alias) {
                    const auto& original = inputs[*allocation.alias];
                    result.ptr = original.ptr;
                    result.resource = original.resource;
                }
                if (returns_span) {
                    result.ptr.lifetime = std::min(result.ptr.lifetime, receiver_lifetime);
                    for (key i = 0; i < signature.parameters.size(); ++i) {
                        const auto& param = std::get<parameter_symbol>(context[signature.parameters[i]].value);
                        if (detail::span_view(context.declarations, param.type)) result.ptr.lifetime = std::min(result.ptr.lifetime, inputs[i].ptr.lifetime);
                        if (is_array_type(param.type) || is_class_type(param.type))
                            result.ptr.lifetime = std::min(result.ptr.lifetime, handle_view_lifetime(call.arguments[i]));
                    }
                }
                if (allocation.fixed_elements) result.storage.emplace().length = allocation.fixed_elements;
                if (allocation.elements) {
                    auto& storage = result.storage.emplace();
                    storage.length = exact_size(inputs[*allocation.elements].range);
                    const auto count = name(call.arguments[*allocation.elements]);
                    if (!layout.exposed.contains(count)) storage.count = count;
                }
                if (result.storage) result.storage->requires_nonnull = allocation.requires_nonnull;
                if (context[*target].scalar) {
                    const auto& scalar = context.declarations.scalars[*context[*target].scalar];
                    restrict_value(result, double_equals, fact{ bounds(scalar) });
                }
                if (result.range.lo != result.range.hi) {
                    if (auto range = specialized_bounds(node, *target, inputs))
                        restrict_value(result, double_equals, fact{ *range });
                }
                if (const auto& length = effects.length) {
                    restrict_value(result, greater_equals, constant(length->minimum));
                    if (length->maximum) restrict_value(result, less_equals, constant(*length->maximum));
                    if (length->parameter) constrain_length(result, inputs[*length->parameter], length->equal);
                }
                if (sequence(signature.return_type) && result.range.lo == result.range.hi) result.ptr.length = result.range.lo;
                if (const auto& form = effects.linear) {
                    const auto& input = inputs[form->parameter];
                    const auto limits = domain(form->arithmetic_type);
                    if (contains(limits, input.range)) {
                        const auto scaled = product(input.range, { form->coefficient, form->coefficient });
                        const auto range = sum(scaled, { form->offset, form->offset });
                        restrict_value(result, double_equals, fact{ wrapped(range, limits) });
                        result.linear = transform(input, form->arithmetic_type, form->coefficient, form->offset);
                        if (form->coefficient == 1 && contains(limits, range))
                            restrict_value(result, form->offset < 0 ? less : form->offset > 0 ? greater : double_equals, input);
                    }
                }
                const auto& returned = effects.returned_parameters;
                if (!returned.empty()) {
                    const auto source_type = [&](key i) {
                        if (inputs[i].widened_from != type_symbol::error) return inputs[i].widened_from;
                        return std::get<parameter_symbol>(context[signature.parameters[i]].value).type;
                    };
                    const auto& first = inputs[returned.front()];
                    auto from = source_type(returned.front());
                    auto range = first.range;
                    result.origin = first.origin;
                    result.alternatives = first.alternatives;
                    result.linear = first.linear;
                    for (auto i : returned) {
                        merge(range, inputs[i].range, {}, false);
                        join_origins(result, inputs[i]);
                        if (from != source_type(i)) from = type_symbol::error;
                        if (inputs[i].linear != result.linear) result.linear.reset();
                    }
                    result.record_widening(from, signature.return_type);
                    restrict_value(result, double_equals, fact{ range });
                    if (std::ranges::all_of(returned, [&](key i) { return proves(inputs[i], bang_equals, constant(0)); }))
                        restrict_value(result, bang_equals, constant(0));
                }
                std::optional<bool> constant_domain;
                for (const auto& condition : conditions) {
                    if (condition.when_result_true) continue;
                    const auto left = operand(condition.left, inputs, result);
                    const auto right = operand(condition.right, inputs, result);
                    if (!condition.postcondition) {
                        // Global initializers have no enclosing function to replay.
                        if (!current_function && diagnosing && (std::holds_alternative<contract_call>(condition.left) ||
                                                               std::holds_alternative<contract_call>(condition.right))) {
                            if (!constant_domain) {
                                std::vector<decimal_bound> constants;
                                for (const auto& input : inputs) {
                                    if (input.range.lo != input.range.hi || input.range.lo < -number_type(UINT64_MAX) ||
                                        input.range.hi > UINT64_MAX) break;
                                    constants.push_back(literal(input.range.lo));
                                }
                                if (trial) trial->requires_replay = true;
                                constant_domain = constants.size() == inputs.size() && proof::accepts_constants(context, *target, constants);
                            }
                            if (*constant_domain) continue;
                        }
                        std::optional<contract_guard> guard;
                        if (condition.guard) {
                            const auto& flag = inputs[condition.guard->parameter];
                            const auto active = condition.guard->when_true;
                            if (flag.range.lo == flag.range.hi) {
                                if ((flag.range.lo != 0) != active) continue;
                            } else if (const auto index = position(flag); index != none) {
                                guard = contract_guard{ index, active };
                                if (std::ranges::any_of(assumptions, [&](const auto& test) {
                                    return test.guard == guard && test.operation == condition.operation &&
                                           entry_operand(left) == test.left && entry_operand(right) == test.right;
                                })) continue;
                            }
                        }
                        if (condition.safety) {
                            if (proves(left, condition.operation, right)) continue;
                            const auto inverse = negated(condition.operation);
                            const bool impossible = inverse && proves(left, *inverse, right) &&
                                (!condition.guard || inputs[condition.guard->parameter].range.lo == inputs[condition.guard->parameter].range.hi);
                            if (!impossible && tree[node].unsafe_context) continue;
                            if (!impossible && collecting && diagnosing && current_function && context.function_syntax(*current_function).unsafe_call) {
                                const auto a = entry_operand(left);
                                const auto b = entry_operand(right);
                                if (a && b && *a != *b) {
                                    comparison_contract test{ false, *a, condition.operation, *b, tree[node].span,
                                        guard ? guard : path_guard(values), false, true };
                                    if (!std::ranges::contains(collecting->conditions, test)) collecting->conditions.push_back(test);
                                }
                            }
                            const auto description = context[*target].name + " (" + describe_contract(context, *target, condition) + ")";
                            if (auto* issue = contract_error(node, impossible ? msg::safety_false : msg::safety_unproven, description))
                                suggest_call_requirement(*issue, node, call, signature, inputs, conditions, condition, guard);
                            continue;
                        }
                        const proof::obligation goal{ proof::check::precondition, &condition };
                        if (tree[node].checked_prefix && diagnosing && !proves(left, condition.operation, right) &&
                            !std::holds_alternative<contract_call>(condition.left) && !std::holds_alternative<contract_call>(condition.right)) {
                            const auto inverse = negated(condition.operation);
                            const bool conditional = condition.guard && inputs[condition.guard->parameter].range.lo != inputs[condition.guard->parameter].range.hi;
                            if (conditional || !inverse || !proves(left, *inverse, right)) {
                                if (collecting) continue;
                                if (planning_checks && current_function && proof::implied(context, *current_function, node, goal)) continue;
                                auto failure = check_failure;
                                if (condition.failure.length) {
                                    const auto& failures = context.files[target->file_index].contract_failures;
                                    if (const auto it = failures.find(condition.failure.offset); it != failures.end()) failure = it->second;
                                }
                                if (checked(node, {condition.left, condition.operation, condition.right, condition.guard, failure})) continue;
                            }
                        }
                        if (require(values, node, left, condition.operation, right, guard, goal)) continue;
                        binding_diagnostic* issue;
                        if (current_function && context.function_syntax(*current_function).contracts.accepts_all &&
                            condition.operation == bang_equals && right.range == interval{ 0, 0 } && integer_parameter(left)) {
                            issue = contract_error(node, msg::requires_all_zero, source.symbols[left.origin].name, goal);
                        } else {
                            const auto& name = context[*target].name;
                            issue = contract_error(node, msg::precondition_failed, name.substr(0, name.find('$')) + " (" + describe_contract(context, *target, condition) + ")", goal);
                        }
                        if (issue) suggest_call_requirement(*issue, node, call, signature, inputs, conditions, condition, guard);
                    } else {
                        // A caller can instantiate a result bound with an
                        // expression that already has a stricter upper bound.
                        const bool direct = std::holds_alternative<result_operand>(condition.left);
                        if (!direct && !std::holds_alternative<result_operand>(condition.right)) continue;
                        const auto op = direct ? condition.operation : reversed(condition.operation);
                        const auto& input = direct ? right : left;
                        if (op == less || op == less_equals) constrain_upper(result, input, op == less);
                        else restrict_value(result, op, input);
                    }
                }
                if (inputs.size() == 2 && function.inlining != inline_policy::none && !function.external() &&
                    signature.dispatch_targets.empty() && !source.closures.empty() &&
                    (is_optional(signature.return_type) || (context.trace_evaluation && observations && diagnosing)))
                    observe_forwarder(*target, call, inputs.front(), result);
                return result;
            }

            // A skipped suffix has no argument, index or assignment effects.
            // Save the state *after* computing each receiver, since that part ran.
            void guard_chain(const state& values, node_id receiver) {
                if (!chain || !chain->active) return;
                const auto present = read(values, receiver).present;
                if (present == true) return;
                if (chain->skipped) join(*chain->skipped, values, false);
                else chain->skipped = values;
                if (present == false) {
                    chain->active = false;
                    diagnosing = false;
                }
            }

            fact evaluate_chain(state& values, node_id body) {
                chain_paths paths;
                const auto outer = std::exchange(chain, &paths);
                const bool report = diagnosing;
                auto result = evaluate(values, body);
                diagnosing = report;
                chain = outer;
                if (!paths.active) {
                    values = std::move(*paths.skipped);
                    result = {};
                    result.present = false;
                } else if (paths.skipped) {
                    join(values, *paths.skipped, false);
                    result.present.reset();
                } else if (!is_optional(type(body))) result.present = true;
                return result;
            }

            void enqueue(graph_frame& target, block_id block, state values, bool back_edge) {
                if (!target.solving) return;
                auto& entry = target.entries[block.index];
                if (!entry) entry = std::move(values);
                else if (!propagate(*entry, values, back_edge)) return;
                target.pending.push_back(block.index);
            }

            void yield_value(graph_frame& target, fact value) {
                if (!target.solving) return;
                if (target.result) join_fact(*target.result, value, domain(target.type), false);
                else target.result = std::move(value);
            }

            void check_exit(state& values, node_id statement) {
                const auto result = std::get<return_statement>(tree[statement].value).expression;
                auto value = result ? evaluate(values, *result) : fact{};
                if (result && bound(*result).noreturn) return;
                if (sum_loop && result && result->index == sum_loop->result.index)
                    value.range = { 0, sum_loop->maximum };
                // A returned place has a separate reference source contract.
                const bool forwards_span = result && value.ptr.lifetime == caller_span && detail::span_view(context.declarations, type(*result));
                if (result && value.ptr.lifetime != none && !forwards_span && (!current_function || context.function_syntax(*current_function).result_reference == borrow_kind::none))
                    error(*result, msg::address_escape);
                check_return(values, result.value_or(statement), value);
            }

            void evaluate_transfer(state& values, node_id statement) {
                const auto& syntax = tree[statement].value;
                if (std::holds_alternative<return_statement>(syntax)) return check_exit(values, statement);
                if (const auto* raised = std::get_if<throw_statement>(&syntax)) {
                    evaluate(values, raised->expression);
                    record_exception(values);
                    return;
                }
                const auto* exit = std::get_if<break_statement>(&syntax);
                std::optional<fact> result;
                if (exit && exit->expression) result = evaluate(values, *exit->expression);
                const auto target = source.loop_targets.find(statement.index);
                if (target == source.loop_targets.end()) return;
                // A break in a nested expression can transfer directly into
                // the graph of an enclosing loop, bypassing normal completion.
                for (auto* scope = frame; scope; scope = scope->outer) {
                    if (!scope->solving) return;
                    for (const auto& loop : scope->graph.loops) {
                        if (loop.owner.index != target->second.index) continue;
                        if (result && loop.yields) yield_value(*scope, std::move(*result));
                        if (const auto* edge = scope->graph.transfer(statement))
                            for (auto decl : edge->releases)
                                if (auto id = source.binding_for(decl); id && !borrowed_field(id->index)) apply_release(values, symbol_type(id->index));
                        const auto edge = exit ? loop.exit : loop.resume;
                        enqueue(*scope, edge, values, !exit);
                        return;
                    }
                }
            }

            fact evaluate_control(state& values, node_id node, const control_expression& control) {
                if (control.kind == control_kind::transfer) {
                    evaluate_transfer(values, control.statement);
                    return {};
                }
                const auto* graph = file.flow_for(node);
                if (!graph) return {};
                graph_frame inner(*graph, frame, type(node), values);
                auto outer = std::exchange(exceptional, std::nullopt);
                analyze_graph(node, inner, diagnosing);
                exceptional = std::move(outer);
                if (inner.failures) record_exception(*inner.failures);
                if (auto& exit = inner.entries[graph->fallthrough.index]) values = std::move(*exit);
                auto value = inner.result.value_or(fact{ domain(type(node)) });
                if (bound(node).optional_exit) {
                    if (inner.result) value.present.reset();
                    else value.present = false;
                }
                return value;
            }

            // Only compare addresses already computed by the source program.
            // Re-evaluating an array index here could repeat its side effects.
            std::optional<evaluation_result::pointer_limit> pointer_limit(const state& values, const address& p, std::size_t stride, std::size_t size) const {
                if (!p.bounded || p.null || !stride || !size || p.offset.lo < 0) return {};
                const auto file = source.scope.file_index;
                if (p.length >= 0) {
                    const number_type bytes = p.length * stride + p.trailing_bytes;
                    if (p.offset.lo * stride + size > bytes) return evaluation_result::insufficient_storage{};
                    if (p.offset.hi * stride + size <= bytes || bytes > SIZE_MAX) return {};
                    const auto last = static_cast<std::size_t>(bytes - size);
                    if (p.origin) return evaluation_result::offset_limit{ *p.origin, last };
                } else if (p.origin && p.origin->source == evaluation_result::pointer_origin::kind::array) {
                    const auto original = context.declarations.layout_of(type({ p.origin->index })).size;
                    if (original) return evaluation_result::array_limit{ p.origin->index, original, size };
                } else if (p.count != none) {
                    const auto* count = std::get_if<parameter_symbol>(&source.symbols[p.count].value);
                    if (!count || count->by_address() || count->requires_constant || !is_integer(count->type) || integer_width(count->type) > 64) return {};
                    const auto available = get(values, p.count).range;
                    const std::size_t required = 1 + (size - 1) / stride;
                    if (available.hi < p.offset.lo + required) return evaluation_result::insufficient_storage{};
                    if (available.lo >= p.offset.hi + required) return {};
                    if (p.offset.lo == p.offset.hi)
                        return evaluation_result::count_limit{ { file, p.count }, static_cast<std::size_t>(p.offset.lo + required), {}, stride };
                    if (p.origin) return evaluation_result::count_limit{ { file, p.count }, required, p.origin, stride };
                }
                return {};
            }

            std::size_t pointer_stride(const address& p, type_symbol from) const {
                if (!is_pointer(from) || pointee(from) == type_symbol::void_type) return p.erased_stride;
                return context.declarations.layout_of(pointee(from)).size;
            }

            void cast_address(const state& values, node_id node, address& p, type_symbol from, type_symbol to, bool checked) {
                if (p.cv & ~qualifiers(to)) error(node, msg::storage_required);
                if (is_pointer(from)) p.remember_element(from);
                p.cv |= qualifiers(to);
                const auto stride = pointer_stride(p, from);
                if (pointee(to) == type_symbol::void_type) {
                    p.erased_stride = stride;
                    return;
                }
                const auto size = context.declarations.layout_of(pointee(to)).size;
                const auto limit = checked ? pointer_limit(values, p, stride, size) : std::nullopt;
                if (limit && diagnosing && checks) {
                    checks->pointer_limits[node.index] = *limit;
                    if (p.origin && p.origin->source != evaluation_result::pointer_origin::kind::parameter &&
                        !std::holds_alternative<evaluation_result::insufficient_storage>(*limit))
                        checks->pointer_origins.insert(p.origin->index);
                }
                const bool interior = checked && (limit || (p.length >= 0 && p.offset.hi * stride + size <= p.length * stride + p.trailing_bytes));
                p.erased_stride = 0;
                if (!stride || !size || p.null) return;
                if (stride == size) {
                    p.inside |= interior;
                    return;
                }
                // Convert whole elements only. A new step that doesn't divide
                // the old offset cannot claim the preceding partial element.
                const auto low = p.offset.lo * stride;
                const auto high = p.offset.hi * stride;
                const bool rebase = low == high && low % size != 0;
                // An address shifted in a byte view can land inside the
                // original element. Casting back does not restore its type.
                if (p.storage_element == pointee(to) && (rebase || (low != high && stride % size != 0)))
                    p.storage_element = type_symbol::void_type;
                if (p.length >= 0) {
                    const number_type bytes = p.length * stride + p.trailing_bytes - (rebase ? low : 0);
                    p.length = bytes / size;
                    p.trailing_bytes = static_cast<std::size_t>(bytes % size);
                }
                if (rebase) {
                    p.offset = { 0, 0 };
                    p.rebased = true;
                    p.origin.reset();
                } else {
                    p.offset = { low / size, (high + size - 1) / size };
                }
                p.count = none;
                p.inside = interior;
            }

            // An inline array supplied to a stored parameter is initialized
            // in the final field. Only its elements can carry escaping references,
            // and the literal is checked when binding the actual arguments.
            void initialize_array_field(node_id input, fact& value) const {
                if (!is_fixed_array(type(input))) return;
                const auto id = name(input);
                if (id == none) return;
                const auto* parameter = std::get_if<parameter_symbol>(&source.symbols[id].value);
                if (parameter && parameter->borrow == borrow_kind::none) value.ptr = {};
            }

            void check_precision(node_id node, const fact& value) {
                if (!diagnosing || collecting) return;
                const auto* input = file.expression_for(node);
                if (!input || !needs_precision_proof(*input) || exactly_representable(value, input->converted_type())) return;
                const auto& types = context.declarations;
                report_failure(node, language(msg::floating_precision, types.spelling(input->converted_type()), types.spelling(input->type)), {}, input->converted_type());
            }

            fact evaluate(state& values, node_id node, key array_scope = none) {
                if (chain && !chain->active) return {};
                auto value = evaluate_node(values, node, array_scope);
                if (!source.checks_for(node).empty()) record_exception(values);
                check_precision(node, value);
                if (const auto* input = file.expression_for(node); input && is_pointer(input->type) &&
                    is_pointer(input->conversion_target) && pointee(input->conversion_target) == type_symbol::void_type) {
                    value.ptr.erased_stride = pointer_stride(value.ptr, input->type);
                    value.ptr.remember_element(input->type);
                    value.ptr.cv |= qualifiers(input->conversion_target);
                }
                return value;
            }

            fact evaluate_node(state& values, node_id node, key array_scope) {
                const auto& syntax = tree[node].value;
                if (const auto* query = std::get_if<unevaluated_expression>(&syntax); query && diagnosing && !collecting && tree[query->operand].checked_prefix && file.expression_for(query->operand)) {
                    // Inspect the operand in isolation, without applying its effects.
                    auto saved = std::exchange(exceptional, std::nullopt);
                    auto copy = values;
                    evaluate(copy, query->operand);
                    exceptional = std::move(saved);
                    return fact{ domain(type_symbol::boolean) };
                }
                if (const auto* control = std::get_if<control_expression>(&syntax)) return evaluate_control(values, node, *control);
                const auto* bound_value = file.expression_for(node);
                if (bound_value && ((bound_value->transfer != value_transfer::none && context.declarations.indirect_result(bound_value->type)) ||
                    (bound_value->operation && bound_value->operation->dynamic_target != type_symbol::error &&
                     context.declarations.indirect_result(bound_value->operation->dynamic_target))))
                    invalidate_aliases(values);
                if (const auto* code = std::get_if<assembly_expression>(&syntax)) {
                    apply_instruction_writes(values, node, *code);
                    if (current_function && returns_to_caller(*code)) {
                        // No Jvav expression describes the value in the ABI
                        // return register or on the VM operand stack.
                        const auto& fn = std::get<function_symbol>(context[*current_function].value);
                        check_return(values, node, fact{ domain(fn.return_type) });
                    }
                    return {};
                }
                if (const auto* var = std::get_if<variable_declaration>(&syntax)) {
                    const auto id = file.symbol_for(node)->index;
                    if (borrowed_field(id)) return {};
                    auto value = evaluate(values, var->initializer, is_fixed_array(optional_base(symbol_type(id))) ? scope(id) : none);
                    if (const auto* input = file.expression_for(var->initializer)) value.record_widening(input->type, symbol_type(id));
                    if (observations && diagnosing) observe_integer(node, var->name, value);
                    if (!is_fixed_array(symbol_type(id))) assign(values, id, std::move(value), var->initializer);
                    return {};
                }
                if (const auto* selection = std::get_if<match_statement>(&syntax)) {
                    // A transfer can finish an arm without producing a value
                    // or reaching the continuation of the expression.
                    using path = std::optional<state>;
                    path active{ std::move(values) };
                    std::optional<fact> result;
                    analyze_match(*selection, active,
                        [&](path& branch, node_id child) { if (branch) evaluate(*branch, child); },
                        [&](path& branch, node_id test, bool truth) {
                            if (!branch) return;
                            const auto range = read(*branch, test).range;
                            if (range.lo == range.hi && (range.lo != 0) != truth) branch.reset();
                            else refine(*branch, test, truth);
                        },
                        [&](path& into, const path& from) {
                            if (!into) into = from;
                            else if (from) join(*into, *from, false);
                        },
                        [&](path& branch, node_id body) {
                            if (!branch) return;
                            auto value = evaluate(*branch, body);
                            if (bound(body).noreturn) {
                                branch.reset();
                                return;
                            }
                            if (bound(body).conversion == implicit_conversion::optional_wrap) value.present = true;
                            if (!result) result = std::move(value);
                            else join_fact(*result, value, domain(type(node)), false);
                        });
                    if (active) values = std::move(*active);
                    return result.value_or(fact{});
                }
                if (const auto* attempt = std::get_if<try_expression>(&syntax)) {
                    auto outer = std::exchange(exceptional, std::nullopt);
                    auto value = evaluate(values, attempt->body);
                    auto failed = std::exchange(exceptional, std::move(outer));
                    if (!failed) return value;
                    if (attempt->kind == try_kind::optional) join(values, *failed, false);
                    bool exhaustive = attempt->kind == try_kind::optional || attempt->kind == try_kind::forced;
                    for (const auto& handler : attempt->handlers) {
                        auto branch = *failed;
                        if (handler.guard) {
                            evaluate(branch, *handler.guard);
                            join(*failed, branch, false);
                        }
                        const auto alternate = evaluate(branch, handler.body);
                        if (alternate.ptr.lifetime != none) error(handler.body, msg::address_escape);
                        join(values, branch, false);
                        exhaustive |= !handler.guard && catches_all(file.source, handler.pattern);
                    }
                    if (!exhaustive) record_exception(*failed);
                    if (value.ptr.lifetime != none) error(attempt->body, msg::address_escape);
                    return read(values, node);
                }
                if (std::holds_alternative<null_expression>(syntax)) {
                    fact value{ domain(type(node)) };
                    if (is_optional(type(node))) value.present = false;
                    else value.ptr.null = true;
                    return value;
                }
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return evaluate(values, group->expression);
                if (const auto* literal = std::get_if<array_expression>(&syntax)) {
                    const auto size = literal->elements.size();
                    auto value = sized_value({ size, size });
                    for (auto item : literal->elements) {
                        const auto element = evaluate(values, item);
                        if (element.ptr.lifetime < array_scope) error(item, msg::address_escape);
                        if (is_fixed_array(type(node))) value.ptr.lifetime = std::min(value.ptr.lifetime, element.ptr.lifetime);
                        if (!sequence(type(item))) continue;
                        if (!value.element_lengths) value.element_lengths = element.range;
                        else merge(*value.element_lengths, element.range, {}, false);
                    }
                    return value;
                }
                if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    if (!call->optional_import) return invoke(values, node, *call);
                    auto present = values;
                    invoke(present, node, *call);
                    join(values, present, false);
                    return read(values, node);
                }
                // A failed template instantiation can leave an unbound operand
                // in the caller while the diagnostic belongs to another file.
                if (!bound_value) return {};
                const auto& access = bound_value->operation;
                if (access && access->operation == dot) {
                    if (is_fixed_array(type(node)) && (is_class_type(access->operand_type) ||
                        (bound(node).category == value_category::lvalue && (is_struct_type(access->operand_type) || is_struct_pointer(access->operand_type))))) {
                        // An inline array has the lifetime of its enclosing object.
                        // A length alone would let a pointer to a local element escape.
                        auto result = read(values, node);
                        result.ptr = field_place(values, node, *access);
                        result.ptr.bounded = true;
                        return result;
                    }
                    if (context.declarations.borrows_region(access->operand_type, type(node))) {
                        auto owner = none;
                        if (const auto* member = std::get_if<unary_expression>(&syntax)) {
                            evaluate(values, member->operand);
                            owner = name(member->operand);
                        } else if (const auto id = file.symbol_for(node)) owner = id->index;
                        // The emitter keeps a temporary owner alive only through
                        // this expression. A stable binding also permits local
                        // copies, subspans and pointers up to its scope exit.
                        auto result = read(values, node);
                        const auto* variable = owner == none ? nullptr : std::get_if<variable_symbol>(&source.symbols[owner].value);
                        const bool stable = owner != none && !layout.exposed.contains(owner) && (!variable || !variable->reassigned);
                        result.ptr.lifetime = stable ? scope(owner) : 0;
                        if (stable && !variable && handle_view_lifetime(node) == caller_span)
                            result.ptr.lifetime = caller_span;
                        return result;
                    }
                    if (is_struct_pointer(access->operand_type) || (access->storage_path && bound(node).category == value_category::lvalue))
                        return load_place(values, node, field_place(values, node, *access));
                    if (is_struct_type(access->operand_type)) {
                        if (const auto* member = std::get_if<unary_expression>(&syntax)) {
                            auto owner = evaluate(values, member->operand);
                            return load_field(values, node, owner, { access->field_index });
                        }
                        if (const auto id = file.symbol_for(node)) {
                            if (borrowed_field(id->index)) return load_place(values, node, field_place(values, node, *access));
                            return load_field(values, node, get(values, id->index), { access->field_index });
                        }
                    }
                }
                if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    const auto array = name(item->array);
                    std::optional<interval> sizes;
                    if (array != none && sequence(type(node))) sizes = get(values, array).element_lengths;
                    const auto p = place(values, node, true);
                    if (sizes && std::holds_alternative<std::monostate>(bound(node).constant)) return sized_value(*sizes);
                    return load_place(values, node, p);
                }
                if (const auto* op = std::get_if<unary_expression>(&syntax)) {
                    if (op->operation == ampersand) {
                        fact value;
                        value.ptr = place(values, op->operand);
                        if (!value.ptr.origin && value.ptr.offset == interval{ 0, 0 })
                            value.ptr.origin = { evaluation_result::pointer_origin::kind::expression, node.index };
                        value.ptr.remember_element(type(node));
                        value.ptr.cv |= qualifiers(type(node));
                        value.ptr.nonnull = true;
                        if (value.ptr.root != none && value.ptr.path.empty() && !borrowed_storage(value.ptr.root)) {
                            const auto element = pointee(type(node));
                            value.ptr.alignment = std::max<std::uint64_t>(value.ptr.alignment, context.declarations.layout_of(element).alignment);
                        }
                        return value;
                    }
                    if (op->operation == star) {
                        return load_place(values, node, place(values, node, true));
                    }
                    if (op->operation == safe_chain) return evaluate_chain(values, op->operand);
                    auto value = evaluate(values, op->operand);
                    if (op->operation == unwrap || op->operation == safe_unwrap) {
                        if (op->operation == safe_unwrap) guard_chain(values, op->operand);
                        if (is_pointer(type(op->operand))) {
                            value.ptr.nonnull = true;
                            value.ptr.null = false;
                        }
                        value.present.reset();
                        if (auto known = constant_fact(bound(node).constant, type(node))) return *known;
                        if (is_integer(type(node)) || type(node) == type_symbol::boolean) {
                            const auto bounds = domain(type(node));
                            if (!contains(bounds, value.range)) value.range = bounds;
                        }
                        return value;
                    }
                    if (op->operation == dot && is_fixed_array(type(op->operand))) return constant(fixed_length(type(op->operand)));
                    if (op->operation == dot && is_array_type(type(op->operand))) {
                        auto count = length_of(value);
                        count.range.hi = std::min(count.range.hi, domain(type_symbol::integer).hi);
                        return count;
                    }
                    if (op->operation == plus) return value;
                    if (op->operation == bang && value.range.lo == value.range.hi) return constant(value.range.lo == 0 ? 1 : 0);
                    if (op->operation == minus && is_integer(type(node)) && integer_width(type(node)) <= 64) {
                        // The positive magnitude of -2147483648 does not fit
                        // in int. Binding folds the signed literal at this node.
                        if (!std::holds_alternative<std::monostate>(bound(node).constant)) return read(values, node);
                        const auto limits = domain(type(node));
                        if (contains(limits, value.range)) {
                            fact result{ wrapped({ -value.range.hi, -value.range.lo }, limits) };
                            result.linear = transform(value, type(node), -1, 0);
                            return result;
                        }
                    }
                    if (op->operation == tilde && is_integer(type(node)) && integer_width(type(node)) <= 64) {
                        const auto limits = domain(type(node));
                        if (!contains(limits, value.range)) return read(values, node);
                        const auto mask = limits.lo + limits.hi;
                        return { { mask - value.range.hi, mask - value.range.lo } };
                    }
                    if (op->operation == open_parenthesis) {
                        const auto from = type(op->operand);
                        const auto to = op->cast == cast_kind::checked ? element_type(type(node)) : type(node);
                        if (is_pointer(to)) {
                            if (from == type_symbol::null_pointer || (is_integer(from) && value.range == interval{ 0, 0 })) value.ptr.null = true;
                            if (is_integer(from)) {
                                if (const auto literal = exact_size(value.range)) value.ptr.literal_address = literal;
                            }
                            cast_address(values, node, value.ptr, from, to, op->cast == cast_kind::checked);
                            return value;
                        }
                        if (is_pointer(from)) {
                            value.ptr.remember_element(from);
                            value.range = value.ptr.null ? interval{ 0, 0 } : domain(to);
                            value.ptr.erased_stride = pointer_stride(value.ptr, from);
                            value.ptr.cv |= qualifiers(from);
                            return value;
                        }
                        if (is_integer(to) && (is_integer(from) || from == type_symbol::boolean)) {
                            const auto limits = domain(to);
                            if (contains(limits, value.range)) {
                                value.record_widening(from, to);
                                return value;
                            }
                        }
                    }
                    return read(values, node);
                }
                if (const auto* op = std::get_if<binary_expression>(&syntax)) {
                    if (op->operation != coalesce && op->operation != double_ampersand && op->operation != double_pipe) {
                        // A left-associative chain can be much deeper than the host stack.
                        std::vector<node_id> chain;
                        auto first = node;
                        while (const auto* part = std::get_if<binary_expression>(&tree[first].value)) {
                            if (part->operation == coalesce || part->operation == double_ampersand || part->operation == double_pipe) break;
                            chain.push_back(first);
                            first = part->left;
                        }
                        auto value = evaluate(values, first);
                        while (!chain.empty()) {
                            const auto current = chain.back();
                            chain.pop_back();
                            const auto& part = std::get<binary_expression>(tree[current].value);
                            auto right = evaluate(values, part.right);
                            if (!std::holds_alternative<std::monostate>(bound(current).constant)) value = read(values, current);
                            else value = calculate(values, current, part.operation, std::move(value), std::move(right), type(part.left), part.right);
                            if (!chain.empty()) check_precision(current, value);
                        }
                        return value;
                    }
                    auto left = evaluate(values, op->left);
                    if (op->operation == coalesce) {
                        const bool pointer = nullable_pointer(type(op->left));
                        if (pointer) {
                            if (left.ptr.nonnull) return left;
                            if (left.ptr.null) return evaluate(values, op->right);
                        } else {
                            const auto present = left.present;
                            if (type(node) == type(op->left)) left.present = true;
                            else left.present.reset();
                            if (present == true) return left;
                            if (present == false) return evaluate(values, op->right);
                        }
                        auto branch = values;
                        if (pointer) {
                            // The null path rejoins only if the fallback produces a value.
                            const auto id = name(op->left);
                            refine_pointer(branch, id, false);
                            refine_pointer(values, id, true);
                            left.ptr.nonnull = true;
                        }
                        const auto right = evaluate(branch, op->right);
                        if (!bound(op->right).noreturn) {
                            join(values, branch, false);
                            join_fact(left, right, domain(type(node)), false);
                        }
                        return left;
                    }
                    const bool positive = op->operation == double_ampersand;
                    const bool known = left.range.lo == left.range.hi;
                    if (known && (left.range.lo != 0) != positive) return constant(!positive ? 1 : 0);
                    auto branch = values;
                    refine(branch, op->left, positive);
                    const auto right = evaluate(branch, op->right);
                    if (known) values = std::move(branch);
                    else join(values, branch, false);
                    if (right.range.lo == right.range.hi && (known || (right.range.lo != 0) != positive))
                        return constant(right.range.lo);
                    return read(values, node);
                }
                if (const auto* assignment = std::get_if<assignment_expression>(&syntax)) {
                    const auto& op = bound(assignment->target).operation;
                    const bool bits = op && op->bit_projection();
                    const auto storage = bits && op->operation == open_bracket ?
                        std::get<unary_expression>(tree[assignment->target].value).operand : assignment->target;
                    const auto* calculation = assignment->overloaded_compound() ? &std::get<call_expression>(tree[assignment->value].value) : nullptr;
                    std::optional<fact> right;
                    if (!assignment->conditional_write) {
                        if (!calculation) right = evaluate(values, assignment->value);
                        else if (const auto callee = source.symbol_for(assignment->value)) {
                            const auto& fn = std::get<function_symbol>(context[*callee].value);
                            const auto& parameter = std::get<parameter_symbol>(context[fn.parameters.back()].value);
                            if (parameter.borrow == borrow_kind::none || parameter.borrowed_handle())
                                right = evaluate(values, calculation->arguments.back());
                        }
                    }
                    const auto dest = place(values, storage, true);
                    const bool reads_target = bits || assignment->operation != equals || assignment->overloaded_compound();
                    if (!dest.writable || (reads_target && !dest.readable))
                        error(assignment->target, msg::range_permission);
                    const bool direct = !bits && dest.root != none && dest.path.empty() && symbol_type(dest.root) == type(node);
                    auto before = reads_target ? load_place(values, storage, dest) : fact{};
                    if (bits) before = read(values, assignment->target);
                    auto value = calculation ? invoke(values, assignment->value, *calculation, {}, &before, right ? &*right : nullptr)
                                             : right ? std::move(*right) : evaluate(values, assignment->value);
                    if (assignment->operation != equals)
                        value = calculate(values, node, compound_operation(assignment->operation), before, value, type(node), assignment->value);
                    else value.record_widening(type(assignment->value), type(node));
                    if (bound(assignment->target).initializes_field()) initialize_array_field(assignment->value, value);
                    else apply_release(values, type(node));
                    if (dest.root != none && value.ptr.lifetime != none) {
                        const auto* param = std::get_if<parameter_symbol>(&source.symbols[dest.root].value);
                        if (param && param->by_address()) error(node, msg::address_escape);
                    }
                    if (dest.allocation_owner != none) {
                        if (value.ptr.lifetime != none) error(node, msg::address_escape);
                        auto& storage = values[dest.allocation_owner].storage;
                        if (!storage || !storage->live) error(assignment->target, msg::ownership_released);
                        else if (context.declarations.needs_drop(type(node)) && !tree[node].unsafe_context &&
                                 !storage->can_read(dest.offset)) {
                            // Replacement drops the old value. Raw owning
                            // slots require construction before assignment.
                            error(assignment->target, msg::allocation_uninitialized);
                        } else storage->record_write(dest.offset);
                    } else if (direct) {
                        const bool increment = assignment->operation == plus_equals && local_counter(dest.root) &&
                            name(assignment->target) == dest.root && can_increment(before, type(node)) &&
                            !std::holds_alternative<std::monostate>(bound(assignment->value).constant) &&
                            read(values, assignment->value).range == interval{ 1, 1 };
                        assign(values, dest.root, value, assignment->value, increment);
                    } else if (dest.root != none && !dest.path.empty() && is_struct_type(symbol_type(dest.root))) {
                        auto owner = get(values, dest.root);
                        if (dest.shared_path) {
                            // A write through another view can invalidate any
                            // previously tracked pointer into the same storage.
                            owner.ptr.lifetime = std::min(owner.ptr.lifetime, value.ptr.lifetime);
                            owner.links.clear();
                        } else store_field(owner, dest.path, type(node), value);
                        assign(values, dest.root, std::move(owner), assignment->value);
                    } else {
                        const auto* index = std::get_if<subscript_expression>(&tree[ungroup(assignment->target)].value);
                        const bool local_element = dest.root != none && index && name(index->array) == dest.root &&
                            is_fixed_array(symbol_type(dest.root)) && std::holds_alternative<variable_symbol>(source.symbols[dest.root].value);
                        if (value.ptr.lifetime < (local_element ? scope(dest.root) : none)) error(node, msg::address_escape);
                        if (dest.root == none) invalidate_aliases(values);
                        else forget(values, dest.root);
                    }
                    return assignment->postfix ? before : value;
                }
                if (const auto id = name(node); id != none && borrowed_field(id))
                    return load_place(values, node, place(values, node));
                auto result = read(values, node);
                if (observations && diagnosing && std::holds_alternative<name_expression>(syntax))
                    observe_integer(node, tree[node].span, result);
                return result;
            }

            std::optional<bool> transfer(const basic_block& block, state& values) {
                exceptional.reset();
                for (auto decl : block.release_on_entry) {
                    if (const auto id = source.binding_for(decl); id && !borrowed_field(id->index))
                        apply_release(values, symbol_type(id->index));
                }
                for (const auto node : block.operations) {
                    evaluate(values, node);
                    const auto* value = file.expression_for(node);
                    if (value && !std::holds_alternative<assignment_expression>(tree[node].value)) apply_release(values, value->converted_type());
                }
                if (block.yielded) {
                    auto value = evaluate(values, *block.yielded);
                    if (!bound(*block.yielded).noreturn) yield_value(*frame, std::move(value));
                }
                if (block.loop_exit && std::holds_alternative<unreachable_terminator>(block.terminator))
                    evaluate_transfer(values, *block.loop_exit);
                if (const auto* test = std::get_if<conditional_jump>(&block.terminator)) {
                    const auto condition = evaluate(values, test->condition);
                    if (condition.range.lo == condition.range.hi) return condition.range.lo != 0;
                }
                if (const auto* raised = std::get_if<throw_terminator>(&block.terminator)) {
                    evaluate(values, raised->expression);
                    if (block.handlers.empty()) check_unreleased(values, raised->expression, none, false);
                    record_exception(values);
                }
                if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) {
                    check_exit(values, exit->statement);
                } else if (!frame->outer && current_function && std::holds_alternative<end_of_body>(block.terminator)) {
                    check_return(values, std::get<function_symbol>(context[*current_function].value).declaration, {});
                }
                return {};
            }

            // Syntax nodes are in postorder. Read the last live state without
            // evaluating folded expressions or executing unreachable code.
            bool observe_skipped_reads(source_span first, node_id last, const state& values, bool unreachable) const {
                bool found = false;
                for (key n = last.index + 1; n > 0; --n) {
                    const node_id use{ n - 1 };
                    const auto& syntax = tree[use];
                    if (syntax.span.offset < first.offset) break;
                    if (!std::holds_alternative<name_expression>(syntax.value)) continue;
                    const auto id = file.symbol_for(use);
                    if (!id || id->file_index != current_function->file_index || !layout.scopes.contains(id->index)) continue;
                    const auto it = values.find(id->index);
                    if (it == values.end() || !is_integer(symbol_type(id->index))) continue;
                    found = true;
                    observe_integer(use, syntax.span, it->second, unreachable);
                }
                return found;
            }

            void observe_condition(const basic_block& block, const state& values, std::optional<bool> outcome) const {
                node_id condition;
                if (const auto* test = std::get_if<conditional_jump>(&block.terminator)) {
                    if (!outcome) return;
                    condition = test->condition;
                } else {
                    const auto* edge = std::get_if<jump>(&block.terminator);
                    if (!edge || !edge->folded_condition) return;
                    const auto* known = std::get_if<bool>(&bound(*edge->folded_condition).constant);
                    if (!known) return;
                    // Leave deliberate constant conditions such as while (true) alone.
                    condition = ungroup(*edge->folded_condition);
                    if (!observe_skipped_reads(tree[condition].span, condition, values, false)) return;
                    outcome = *known;
                }
                const auto span = tree[condition].span;
                if (!span.length) return;
                const auto message = *outcome ? msg::condition_always_true : msg::condition_always_false;
                observations->warnings.push_back({ span, language(message), diagnostic_severity::warning });
                observations->warnings.back().detail = binding_diagnostic::constant_condition{condition, *outcome};
            }

            void observe_unreachable(node_id owner, const control_flow_graph& graph, const std::vector<std::optional<state>>& entries) const {
                const auto* original = source.flow_for(owner);
                for (const auto& boundary : graph.boundaries) {
                    const auto& block = graph.blocks[boundary.current.index];
                    if (entries[boundary.current.index] || !entries[boundary.previous.index]) continue;
                    const auto* edge = std::get_if<jump>(&graph.blocks[boundary.previous.index].terminator);
                    if (!block.reachable && !(edge && edge->folded_condition)) continue;
                    const auto first = tree[boundary.statement].span;
                    if (!first.length) continue;
                    // Lowering already diagnosed statements dead in the original graph.
                    if (original && original->blocks[boundary.current.index].reachable) {
                        observations->warnings.push_back({ first, language(msg::unreachable), diagnostic_severity::warning });
                        observations->warnings.back().detail = binding_diagnostic::unreachable_code{boundary.statement};
                    }
                    if (!context.trace_evaluation) continue;

                    auto prior = boundary.previous;
                    if (block.predecessors.size() == 1 && entries[block.predecessors.front().index])
                        prior = block.predecessors.front();
                    observe_skipped_reads(first, boundary.last, *entries[prior.index], true);
                }
            }

        public:
            memory_checker(const compilation_context& context, std::span<std::optional<file_layout>> layouts, key index, const evaluation_result& result, std::vector<binding_diagnostic>& diagnostics)
                : context(context), layouts(layouts), layout(layouts[index]->prepare(context)), source(layout.source), diagnostics(diagnostics),
                  file(source, result), tree(file.syntax.tree), language(file.syntax.language) {}

            inferred_contracts infer(node_id owner, flow_observations& flow, std::span<const comparison_contract> proved_relations, inference_trial* attempt = nullptr) {
                trial = attempt;
                inferred_contracts result;
                collecting = &result;
                if (!std::get<function_declaration>(tree[owner].value).template_origin) observations = &flow;
                exits = {};
                run(owner);
                if (!result.conditions.empty() || !result.owned_parameters.empty()) {
                    // Infer the return facts on the domain admitted by the new requirements.
                    exits = {};
                    run(owner);
                }
                collecting = nullptr;
                if (current_function) {
                    const auto& item = context[*current_function];
                    const auto& signature = std::get<function_symbol>(item.value);
                    const auto& contracts = context.function_syntax(*current_function).contracts;
                    result.memory = contracts.memory;
                    for (const auto& requirement : infer_memory(signature, result))
                        if (!std::ranges::contains(result.memory, requirement)) result.memory.push_back(requirement);
                    // Inferred forwarding requirements cannot certify unrelated
                    // unsafe blocks. The memory audit accounts for its own assumptions.
                    if (context.function_syntax(*current_function).unsafe_call) {
                        if (!result.checked_call && (!result.owned_parameters.empty() ||
                            std::ranges::any_of(result.conditions, [](const auto& c) { return c.safety; }))) {
                            const auto first = first_member_node(tree, owner);
                            result.checked_call = first &&
                                std::none_of(tree.nodes.begin() + *first, tree.nodes.begin() + owner.index,
                                             [](const auto& n) { return n.unsafe_context; });
                        }
                    }
                    exits.publish(result, contracts, limits(item, signature.return_type), integer_entries(), proved_relations);
                }
                return result;
            }

            void plan_checks() {
                planning_checks = true;
                check_constant_initializers();
                for (const auto& [index, graph] : source.control_flow) {
                    const auto* fn = std::get_if<function_declaration>(&tree.nodes[index].value);
                    if (fn ? !fn->machine_target.empty() : !std::holds_alternative<block_statement>(tree.nodes[index].value)) continue;
                    run({index});
                }
            }

            void check_constant_initializers() {
                current_function.reset();
                entry_arguments.clear();
                assumptions.clear();
                // Constant bindings are absent from runtime graphs. Only
                // inspect bound initializers, never discarded template arms.
                diagnosing = true;
                state values;
                for (key i = 0; i < tree.nodes.size(); ++i) {
                    const auto* var = std::get_if<variable_declaration>(&tree.nodes[i].value);
                    if (!var || !var->requires_constant || !file.symbol_for({ i }) || !file.expression_for(var->initializer)) continue;
                    evaluate(values, { i });
                }
            }

            void observe_callback(node_id owner, interval range) {
                supplied = std::span(&range, 1);
                flow_observations local;
                infer(owner, local, {});
                supplied = {};
                for (auto& [offset, info] : local.integers) source.integer_values.insert_or_assign(offset, std::move(info));
            }

            void run(node_id owner, evaluation_result* output = nullptr) {
                checks = output;
                proof_attempts = 0;
                if (observations) {
                    observations->integers.clear();
                    observations->callback_inputs.clear();
                    observations->warnings.clear();
                }
                calls.clear();
                indexed_extents.clear();
                assumed_comparisons.clear();
                const auto* graph = file.flow_for(owner);
                if (!graph) return;
                state initial;
                enter(initial, owner);
                graph_frame body(*graph, nullptr, type_symbol::void_type, std::move(initial));
                analyze_graph(owner, body, true);
            }

        private:
            // Solve both function and expression graphs from their actual
            // entry state. Diagnose each block only after its facts converge.
            void analyze_graph(node_id owner, graph_frame& scope, bool report) {
                const auto& graph = scope.graph;
                const auto& blocks = graph.blocks;
                frame = &scope;
                diagnosing = false;
                while (!scope.pending.empty()) {
                    const auto i = scope.pending.front();
                    scope.pending.pop_front();
                    const auto& block = blocks[i];
                    // A terminal function block contributes no successor facts.
                    // Diagnose it once below, with the final incoming state.
                    // Nested graphs can yield values or escape to an outer loop.
                    if (!scope.outer && graph.loops.empty() && block.handlers.empty() &&
                        !std::holds_alternative<jump>(block.terminator) && !std::holds_alternative<conditional_jump>(block.terminator)) continue;
                    auto values = *scope.entries[i];
                    const auto outcome = transfer(block, values);
                    if (scope.outer && exceptional && std::ranges::none_of(block.handlers, [&](const auto& arm) { return catches_all(file.source, arm.pattern); })) {
                        if (scope.failures) join(*scope.failures, *exceptional, false);
                        else scope.failures = *exceptional;
                    }
                    block.for_each_branch([&](block_id target) {
                        const bool handler = std::ranges::any_of(block.handlers, [&](const auto& item) { return item.target == target; });
                        const auto* test = std::get_if<conditional_jump>(&block.terminator);
                        const bool conditional = test && !handler && test->if_true != test->if_false;
                        const bool truth = conditional && test->if_true == target;
                        if (conditional && outcome && *outcome != truth) return;
                        // Keep the original state for handlers and for a second
                        // branch. A single remaining successor can take it directly.
                        const bool last = block.handlers.empty() && (!test || (conditional && (!truth || outcome.has_value())));
                        const auto& outgoing = handler && exceptional ? *exceptional : values;
                        auto incoming = last ? std::move(values) : outgoing;
                        if (conditional) refine(incoming, test->condition, truth);
                        // Lowering also emits backward edges from else arms.
                        // Widen only after the edge has been traversed before.
                        enqueue(scope, target, std::move(incoming), target.index <= i && scope.visited[i]);
                    });
                    scope.visited[i] = true;
                }
                scope.solving = false;
                diagnosing = report;
                if (report) {
                    for (key i = 0; i < blocks.size(); ++i) {
                        if (!scope.entries[i]) continue;
                        const auto outcome = transfer(blocks[i], *scope.entries[i]);
                        if (observations) observe_condition(blocks[i], *scope.entries[i], outcome);
                    }
                    if (observations) observe_unreachable(owner, graph, scope.entries);
                }
                frame = scope.outer;
            }
        };
    }

    static bool has_call_checks(const compilation_context& context, symbol_id id) {
        const auto& fn = std::get<function_symbol>(context[id].value);
        return !fn.inferred.conditions.empty() || !fn.overrides.empty() || !context.function_syntax(id).contracts.conditions.empty() ||
               std::ranges::any_of(fn.parameters, [&](symbol_id param) { return context[param].scalar.has_value(); });
    }

    static bool analyze_memory(compilation_context& context, std::optional<std::size_t> changed, std::size_t worker_count, incremental_analysis* cache = nullptr) {
        const auto files = cache ? std::span(cache->memory_files) : std::span<memory_work>{};
        const auto static_imports = cache ? std::span(cache->static_imports) : std::span<unsigned char>{};
        const auto* extension = changed && cache->extension ? &*cache->extension : nullptr;
        auto* leaves = changed && !cache->leaves.contracts.empty() ? &cache->leaves : nullptr;
        const auto affected = [&](key i) { return !changed || i == *changed || (extension && extension->declarations.contains(i)); };
        const auto revisit = [&](key i, key owner) {
            if (!changed) return true;
            if (i == *changed) return !leaves || !leaves->contracts.contains(owner);
            return extension && extension->declarations.at(i).contains(owner);
        };
        // Incremental binding can reuse callers whose callees have new bodies.
        // Recompute from empty summaries, then diagnose using the settled facts.
        struct work_item {
            symbol_id id;
            node_id owner;
            std::vector<key> callers;
            bool queued = true;
            key revisions = 0;
            flow_observations observations;
            std::vector<comparison_contract> proved_relations;
        };
        std::vector<work_item> work;
        std::vector<std::pair<function_symbol*, inferred_contracts>> retained;
        key total_bodies = 0;
        bool converged = true;
        std::vector<std::optional<file_layout>> layouts(context.files.size());
        std::vector<std::vector<node_id>> contracts(context.files.size());
        std::vector<std::unordered_map<key, key>> by_symbol(context.files.size());
        // Reuse moves summaries into one ordered list. Only a full pass
        // resets the files independently, before building the caller graph.
        for_each_file(context, changed ? 1 : worker_count, [&](key i) {
            auto& source = context.files[i];
            const bool valid = !source.syntax.has_errors() && std::ranges::none_of(source.binding_diagnostics, [](const auto& d) { return d.severity == diagnostic_severity::error; });
            bool needs_layout = !source.control_flow.empty() || !source.evaluated.flows.empty();
            if (changed && i != *changed) {
                // Only bodies that published facts need to hide them during
                // the proof pass. Symbol indices are stable in reused files.
                for (const auto index : files[i].summaries) {
                    auto& fn = std::get<function_symbol>(source.symbols[index].value);
                    retained.emplace_back(&fn, std::exchange(fn.inferred, {}));
                }
                if (valid && extension && affected(i)) {
                    for (const auto index : extension->declarations.at(i)) {
                        const auto& fn = std::get<function_declaration>(source.syntax.tree.nodes[index].value);
                        if (!fn.contracts.conditions.empty()) contracts[i].push_back({index});
                    }
                }
                if (valid && (needs_layout || !contracts[i].empty())) layouts[i].emplace(source);
                return;
            }
            if (!files.empty()) {
                files[i].bodies = 0;
                files[i].summaries.clear();
            }
            source.integer_values.clear();
            if (valid && leaves) {
                source.integer_values = std::move(leaves->integers);
                files[i].bodies = leaves->contracts.size();
                total_bodies += files[i].bodies;
                for (auto& [owner, summary] : leaves->contracts) {
                    if (summary == inferred_contracts{}) continue;
                    const auto symbol = source.symbol_for({owner})->index;
                    files[i].summaries.push_back(symbol);
                    retained.emplace_back(&std::get<function_symbol>(source.symbols[symbol].value), std::move(summary));
                }
            }
            source.evaluated.clear_pointer_checks();
            if (!static_imports.empty() && static_imports[i] && !needs_layout && source.expressions.empty()) return;
            for (auto& item : source.symbols) {
                auto* fn = std::get_if<function_symbol>(&item.value);
                if (!fn) {
                    if (!needs_layout && valid && !source.expressions.empty())
                        needs_layout = needs_initializer_check(source, item);
                    continue;
                }
                if (valid && !fn->default_inputs) {
                    const auto* decl = std::get_if<function_declaration>(&source.syntax.tree[fn->declaration].value);
                    if (decl && decl->patterns.empty() && !decl->contracts.conditions.empty())
                        contracts[i].push_back(fn->declaration);
                }
                fn->inferred = {};
            }
            if (!valid || (!needs_layout && contracts[i].empty())) return;
            // A dirty caller can still request a range-specialized walk of
            // an unchanged callee, so it needs that file's storage layout.
            auto& layout = layouts[i].emplace(source);
            // Every function in the inference queue needs its storage layout.
            // Prepare it while this worker still has the file's symbols hot.
            if (!source.evaluated.flows.empty() || std::ranges::any_of(source.control_flow, [&](const auto& entry) {
                return std::holds_alternative<function_declaration>(source.syntax.tree.nodes[entry.first].value);
            })) layout.prepare(context);
        });
        for (key i = 0; i < context.files.size(); ++i) {
            if (changed && i != *changed) {
                total_bodies += files[i].bodies;
                if (!affected(i)) continue;
            }
            if (!layouts[i]) continue;
            const auto& source = context.files[i];
            for (const auto& [index, graph] : source.control_flow) {
                if (!revisit(i, index)) continue;
                const auto* fn = std::get_if<function_declaration>(&source.syntax.tree.nodes[index].value);
                if (!fn || !fn->machine_target.empty() || !fn->patterns.empty() || fn->has_constant_parameters()) continue;
                const auto id = source.symbol_for({ index });
                if (!id) continue;
                ++total_bodies;
                if (!files.empty()) ++files[i].bodies;
                by_symbol[i].emplace(id->index, work.size());
                work.push_back({ *id, { index }, {} });
            }
        }
        std::deque<key> pending;
        for (key i = 0; i < work.size(); ++i) {
            pending.push_back(i);
            auto& item = work[i];
            const auto& source = context.files[item.id.file_index];
            const auto& tree = source.syntax.tree;
            const auto first = first_member_node(tree, item.owner).value_or(0);
            const auto start = tree[item.owner].span.offset;
            for (key n = item.owner.index; n > first && tree.nodes[n - 1].span.offset >= start; --n) {
                if (!std::holds_alternative<call_expression>(tree.nodes[n - 1].value)) continue;
                const auto target = source.symbol_for({ n - 1 });
                if (!target) continue;
                const auto& functions = by_symbol[target->file_index];
                if (const auto it = functions.find(target->index); it != functions.end()) {
                    auto& callers = work[it->second].callers;
                    if (callers.empty() || callers.back() != i) callers.push_back(i);
                }
            }
        }
        // The queued flag makes each entry in this prefix unique. Workers
        // write only the corresponding observations and speculative result.
        // Entries enqueued during publication belong to the next batch.
        const bool parallel = !changed && worker_count != 1 && work.size() >= 128;
        std::vector<inference_trial> trials;
        auto prepare = [&](bool first) {
            trials.clear();
            if (parallel && pending.size() >= 8) trials.resize(pending.size());
            if (!first && trials.empty()) return;
            for_each_file_group(pending.size(), worker_count, pending.size() / (first ? 64 : 4), [&](key slot) {
                const auto& item = work[pending[slot]];
                return context.files[item.id.file_index].syntax.tree[item.owner].span.length;
            }, [&](key slot) {
                auto& item = work[pending[slot]];
                if (first) item.proved_relations = proof::result_relations(context, item.id);
                if (trials.empty()) return;
                const auto& source = context.files[item.id.file_index];
                std::vector<binding_diagnostic> diagnostics;
                memory_checker checker(context, layouts, item.id.file_index, source.evaluated, diagnostics);
                auto& trial = trials[slot];
                trial.result = checker.infer(item.owner, item.observations, item.proved_relations, &trial);
                if (!diagnostics.empty()) trial.requires_replay = true;
            });
        };
        // Proofs must see empty contracts, even for callees whose settled
        // summaries can be reused by flow inference on an incremental edit.
        prepare(true);
        for (auto& [fn, summary] : retained) fn->inferred = std::move(summary);
        std::unordered_set<const inferred_contracts*> published;
        key slot = 0;
        while (!pending.empty()) {
            if (!trials.empty() && slot == trials.size()) {
                prepare(false);
                published.clear();
                slot = 0;
            }
            const auto index = pending.front();
            auto& item = work[index];
            pending.pop_front();
            item.queued = false;
            auto& source = context.files[item.id.file_index];
            auto& fn = std::get<function_symbol>(source.symbols[item.id.index].value);
            inferred_contracts inferred;
            if (!trials.empty() && trials[slot].current(published)) {
                inferred = std::move(trials[slot].result);
            } else {
                memory_checker checker(context, layouts, item.id.file_index, source.evaluated, source.binding_diagnostics);
                inferred = checker.infer(item.owner, item.observations, item.proved_relations);
            }
            ++slot;
            // A fallback describes only the path where resolution failed.
            if (context.function_syntax(item.id).external()) continue;
            // Facts derived from a single body are not guarantees of every override.
            if (!fn.dispatch_targets.empty() || context.function_syntax(item.id).modifiers.abstract) continue;
            if (fn.inferred == inferred) continue;
            fn.inferred = std::move(inferred);
            if (!trials.empty()) published.insert(&fn.inferred);
            // Recursive arithmetic can tighten an interval one unit at a time.
            // Stop refining it after a bounded number of changes. The final
            // pass still checks all outstanding obligations.
            if (++item.revisions > total_bodies + 8) {
                converged = false;
                continue;
            }
            for (auto caller : item.callers) {
                if (work[caller].queued) continue;
                work[caller].queued = true;
                pending.push_back(caller);
            }
        }
        std::vector<inference_trial>{}.swap(trials);
        // A callee may have changed while its callers kept the same bindings.
        // Publish only the last pass over each caller, never a specialized call.
        for (auto& item : work) {
            auto& source = context.files[item.id.file_index];
            if (!files.empty() && std::get<function_symbol>(source.symbols[item.id.index].value).inferred != inferred_contracts{})
                files[item.id.file_index].summaries.push_back(item.id.index);
            source.integer_values.merge(item.observations.integers);
            for (auto& warning : item.observations.warnings) source.binding_diagnostics.push_back(std::move(warning));
        }
        // Specialize editor observations only. The ordinary closure summary
        // and its proof obligations must remain valid for arbitrary callers.
        for (const auto& item : work) {
            for (const auto& [owner, range] : item.observations.callback_inputs) {
                const auto index = item.id.file_index;
                auto& source = context.files[index];
                std::vector<binding_diagnostic> ignored;
                memory_checker checker(context, layouts, index, source.evaluated, ignored);
                checker.observe_callback({owner}, range);
            }
        }
        const auto has_contract = [&](symbol_id id) {
            return context[id].scalar || has_call_checks(context, id) || !context.function_syntax(id).contracts.ownership.empty();
        };
        // Contract inference has converged. Selecting bodies only reads those
        // summaries. Proofs can consult earlier diagnostics, so run them in order.
        std::vector<std::unordered_set<key>> selected(context.files.size());
        auto select_bodies = [&](key file_index) {
            if (!layouts[file_index]) return;
            const auto& source = context.files[file_index];
            const auto& tree = source.syntax.tree;
            // Skip a second traversal for bodies with no obligations.
            auto& owners = selected[file_index];
            key first = 0;
            for (auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* declaration = std::get_if<function_declaration>(&tree[member].value);
                const auto owner = declaration ? member.index : tree.root.index;
                const auto begin = first;
                first = member.index + 1;
                if (!revisit(file_index, owner)) continue;
                // All top-level initializers share a graph. Once selected, the
                // checker visits every initializer, including constant bindings.
                if (!declaration && owners.contains(owner)) continue;
                for (key i = begin; i <= member.index; ++i) {
                    const auto& syntax = tree.nodes[i].value;
                    const auto* expr = source.expression_for({ i });
                    const auto* call = std::get_if<call_expression>(&syntax);
                    bool needed = (expr && (needs_precision_proof(*expr) || native_memory(expr->type) ||
                        (expr->operation && is_struct_pointer(expr->operation->operand_type)))) ||
                        std::holds_alternative<subscript_expression>(syntax);
                    if (const auto* op = std::get_if<binary_expression>(&syntax))
                        needed |= op->operation == slash || op->operation == percent;
                    if (const auto* op = std::get_if<assignment_expression>(&syntax))
                        needed |= op->operation == slash_equals || op->operation == percent_equals;
                    if (const auto id = source.symbol_for({ i }); id) {
                        if (!call) {
                            needed |= context[*id].scalar.has_value();
                            if (std::holds_alternative<function_declaration>(syntax)) needed |= has_contract(*id);
                        } else if (const auto* signature = std::get_if<function_symbol>(&context[*id].value)) {
                            const auto& callee = context.function_syntax(*id);
                            // Forwarding parameters acquire their access mode after instantiation.
                            needed |= has_contract(*id) || signature->resource.action != resource_action::none ||
                                      callee.unsafe_call || (callee.external() && callee.external()->c_variadic) ||
                                      std::ranges::any_of(signature->parameters, [&](symbol_id p) { return std::get<parameter_symbol>(context[p].value).borrow != borrow_kind::none; });
                        }
                    }
                    if (call) {
                        needed |= source.indirect_calls.contains(i) || call->instruction == instruction_kind::fault_transfer || call->instruction == instruction_kind::native_syscall ||
                                  call->instruction == instruction_kind::assume || call->instruction == instruction_kind::assume_bounds;
                    }
                    if (needed) {
                        owners.insert(owner);
                        break;
                    }
                }
            }
            // The enclosing graph stops at closure creation, never entering its body.
            for (const auto& [index, closure] : source.closures)
                owners.insert(std::get<lambda_expression>(tree.nodes[index].value).declaration.index);
            if (!owners.empty()) layouts[file_index]->prepare(context);
        };
        if (changed) {
            for (key i = 0; i < context.files.size(); ++i)
                if (affected(i)) select_bodies(i);
        } else for_each_file(context, worker_count, select_bodies);

        auto check_file = [&](key file_index, std::vector<binding_diagnostic>& diagnostics) {
            if (!layouts[file_index]) return;
            auto& source = context.files[file_index];
            const auto& tree = source.syntax.tree;
            // Only revisit explicit preconditions once inferred facts have settled.
            for (auto declaration : contracts[file_index]) {
                const auto& conditions = std::get<function_declaration>(tree[declaration].value).contracts.conditions;
                const auto call = std::ranges::find_if(conditions, [](const auto& test) {
                    return !test.postcondition && (std::holds_alternative<contract_call>(test.left) ||
                                                   std::holds_alternative<contract_call>(test.right));
                });
                if (call == conditions.end()) continue;
                const auto id = source.symbol_for(declaration);
                if (id && !proof::defined_preconditions(context, *id))
                    diagnostics.push_back({ call->span, source.syntax.language(msg::contract_domain) });
            }
            const auto& owners = selected[file_index];
            if (owners.empty()) return;
            memory_checker checker(context, layouts, file_index, source.evaluated, diagnostics);
            const bool initializers = !changed || file_index == *changed;
            if (initializers) checker.check_constant_initializers();
            for (const auto& [index, graph] : source.control_flow) {
                if (!owners.contains(index) && !(initializers && std::holds_alternative<block_statement>(tree.nodes[index].value))) continue;
                const auto* fn = std::get_if<function_declaration>(&tree.nodes[index].value);
                if (fn && !fn->machine_target.empty()) continue;
                if (const auto instances = source.instances.find(index); instances != source.instances.end()) {
                    for (auto& instance : instances->second) {
                        instance.evaluated.clear_pointer_checks();
                        memory_checker(context, layouts, file_index, instance.evaluated, diagnostics).run({ index }, &instance.evaluated);
                    }
                } else checker.run({ index }, &source.evaluated);
            }
        };
        if (changed) {
            for (key i = 0; i < context.files.size(); ++i)
                if (affected(i)) check_file(i, context.files[i].binding_diagnostics);
            return converged;
        }
        // Proofs can reject a callee after an earlier error. Stage diagnostics
        // against a read-only snapshot, then replay from the first error,
        // including that file so later proofs within it see the error too.
        std::vector<std::vector<binding_diagnostic>> staged(context.files.size());
        if (worker_count != 1) for_each_file(context, worker_count, [&](key i) { check_file(i, staged[i]); });
        bool replay = worker_count == 1;
        for (key i = 0; i < context.files.size(); ++i) {
            if (!layouts[i]) continue;
            auto& source = context.files[i];
            replay |= std::ranges::any_of(staged[i], [](const auto& d) { return d.severity == diagnostic_severity::error; });
            if (replay) {
                source.evaluated.clear_pointer_checks();
                check_file(i, source.binding_diagnostics);
            } else {
                for (auto& message : staged[i]) source.binding_diagnostics.push_back(std::move(message));
            }
        }
        return converged;
    }

    // Most try expressions just propagate a callee's exceptions. Only
    // check_range and invoke can add a runtime check: a checked integer,
    // a scalar argument to a checked call, or a comparison precondition.
    static bool needs_runtime_checks(const compilation_context& context, const compilation_unit_result& file) {
        const auto& nodes = file.syntax.tree.nodes;
        for (key i = 0; i < nodes.size(); ++i) {
            if (!nodes[i].checked_prefix) continue;
            if (!context.declarations.scalars.empty()) {
                const auto* value = file.expression_for({i});
                if (value && is_integer(value->type)) return true;
            }
            const auto target = file.symbol_for({i});
            if (target && std::holds_alternative<function_symbol>(context[*target].value) && has_call_checks(context, *target)) return true;
        }
        return false;
    }

    void plan_runtime_checks(compilation_context& context) {
        plan_runtime_checks(context, {});
    }

    void plan_runtime_checks(compilation_context& context, lifetime_scope scope) {
        std::vector<std::optional<file_layout>> layouts;
        for (key i = 0; i < context.files.size(); ++i) {
            if (!scope.includes(i)) continue;
            auto& file = context.files[i];
            file.runtime_checks.clear();
            if (!file.syntax.has_exception_syntax || file.syntax.has_errors() ||
                std::ranges::any_of(file.binding_diagnostics, [](const auto& d) { return d.severity == diagnostic_severity::error; }) ||
                !needs_runtime_checks(context, file)) continue;
            if (layouts.empty()) {
                layouts.resize(context.files.size());
                for (key j = 0; j < context.files.size(); ++j) layouts[j].emplace(context.files[j]);
            }
            std::vector<binding_diagnostic> ignored;
            memory_checker(context, layouts, i, file.evaluated, ignored).plan_checks();
        }
    }

    void check_memory(compilation_context& context, std::size_t worker_count) {
        validate_scalars(context);
        analyze_memory(context, {}, worker_count);
    }

    void check_memory(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t>& changed) {
        validate_scalars(context);
        // A capped recursive summary can depend on the number of bodies,
        // which changes even when a previously valid caller gains an error.
        if (!cache.memory_converged) changed.reset();
        cache.memory_files.resize(context.files.size());
        auto scope = changed;
        if (cache.extension && cache.memory_converged) {
            scope = cache.extension->consumer;
            for (key i = 0; i < context.files.size(); ++i) {
                if (i == *scope) continue;
                if (!cache.saved[i].instances.empty() || !context.files[i].instances.empty()) {
                    scope.reset();
                    break;
                }
            }
        }
        cache.memory.update(context, scope, [&](auto local) {
            if (local && cache.extension) {
                // Evaluation rebuilt the flows. Only proofs for stable node IDs
                // survive, never an old constant value or a specialized graph.
                for (key i = 0; i < context.files.size(); ++i) {
                    if (i == *local) continue;
                    auto& prior = cache.saved[i].evaluated;
                    auto& current = context.files[i].evaluated;
                    current.pointer_limits = std::move(prior.pointer_limits);
                    current.pointer_origins = std::move(prior.pointer_origins);
                    current.proven_span_indices = std::move(prior.proven_span_indices);
                }
            }
            cache.memory_converged = analyze_memory(context, local, local ? 1 : 0, &cache);
        });
        if (!scope) changed.reset();
    }
}
