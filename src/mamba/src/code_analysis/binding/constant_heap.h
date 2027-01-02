#pragma once

#include <code_analysis/binding/allocation.h>

#include <algorithm>
#include <charconv>
#include <unordered_map>
#include <utility>

namespace mamba::detail {
    enum class constant_failure { dynamic, operation, limit, invalid_source, frozen, dangling, uninitialized, cyclic };

    template<class Integer>
    Integer constant_integer(const constant_value& value) {
        if (const auto* n = std::get_if<std::int32_t>(&value)) {
            if (std::in_range<Integer>(*n)) return static_cast<Integer>(*n);
        } else if (const auto* n = std::get_if<sized_integer>(&value)) {
            Integer result;
            const auto end = n->decimal.data() + n->decimal.size();
            const auto parsed = std::from_chars(n->decimal.data(), end, result);
            if (parsed.ec == std::errc{} && parsed.ptr == end) return result;
        }
        throw constant_failure::operation;
    }

    inline std::size_t constant_count(const constant_value& value) {
        return constant_integer<std::size_t>(value);
    }

    // All handles in frames, including aliases in aggregates, are const. Only
    // this evaluation owns the corresponding writable handles. A nested call
    // shares them, an independent constant initializer gets a separate heap.
    class constant_heap {
        using failure = constant_failure;
        std::unordered_map<const array_value*, std::shared_ptr<array_value>> writable;
        std::size_t& remaining;
        const constant_heap* parent;

        using visited = std::unordered_map<const array_value*, bool>;

        static void visit(const constant_value& value, visited& reachable, unsigned depth) {
            const auto* address = std::get_if<constant_pointer>(&value);
            const auto* aggregate = std::get_if<constant_array>(&value);
            if (!address && !aggregate) return;
            const auto& object = address ? address->storage : *aggregate;
            if (address && (object->elements.empty() || address->offset > object->elements.size())) throw failure::dangling;
            if (depth > 256) throw failure::limit;
            if (auto [entry, fresh] = reachable.emplace(object.get(), false); !fresh) {
                if (!entry->second) throw failure::cyclic;
                return;
            }
            for (const auto& field : object->elements) {
                if (std::holds_alternative<std::monostate>(field) && !is_pointer(object->allocation)) throw failure::uninitialized;
                visit(field, reachable, depth + 1);
            }
            reachable.at(object.get()) = true;
        }

    public:
        explicit constant_heap(std::size_t& budget, const constant_heap* parent = nullptr) : remaining(budget), parent(parent) {}
        constant_heap(const constant_heap&) = delete;
        constant_heap& operator=(const constant_heap&) = delete;

        ~constant_heap() {
            // Also break cycles in discarded temporaries and on exceptional exits.
            for (const auto& [key, object] : writable) object->elements.clear();
        }

        constant_value publish(constant_value value) {
            visited reachable;
            visit(value, reachable, 0);
            // A nested initializer can inspect a caller's data, but publishing
            // an alias while the caller still owns writes would unfreeze it.
            for (auto* outer = parent; outer; outer = outer->parent)
                for (const auto& [key, complete] : reachable)
                    if (outer->writable.contains(key)) throw failure::frozen;
            for (const auto& [key, complete] : reachable) writable.erase(key);
            return value;
        }

        std::shared_ptr<array_value> allocate(type_symbol type, std::size_t count) {
            if (remaining < sizeof(array_value) || count > (remaining - sizeof(array_value)) / sizeof(constant_value)) throw failure::limit;
            remaining -= sizeof(array_value) + count * sizeof(constant_value);
            auto object = std::make_shared<array_value>();
            object->allocation = type;
            object->elements.resize(count);
            writable.emplace(object.get(), object);
            return object;
        }

        array_value& write(const constant_array& object) {
            const auto found = writable.find(object.get());
            if (found == writable.end()) throw failure::frozen;
            return *found->second;
        }

        static constant_pointer pointer(const constant_value& value) {
            const auto* p = std::get_if<constant_pointer>(&value);
            if (!p) throw failure::operation;
            if (p->storage->elements.empty()) throw failure::dangling;
            return *p;
        }

        static constant_pointer advance(constant_pointer p, const constant_value& offset, bool subtract = false) {
            const auto delta = constant_integer<std::ptrdiff_t>(offset);
            const auto distance = delta < 0 ? 0 - static_cast<std::size_t>(delta) : static_cast<std::size_t>(delta);
            subtract = subtract != (delta < 0);
            const auto count = p.storage->elements.size();
            if (p.offset > count || distance > (subtract ? p.offset : count - p.offset)) throw failure::operation;
            p.offset = subtract ? p.offset - distance : p.offset + distance;
            return p;
        }

        static constant_value read(const constant_pointer& p) {
            if (p.offset >= p.storage->elements.size()) throw failure::operation;
            const auto& value = p.storage->elements[p.offset];
            if (std::holds_alternative<std::monostate>(value)) throw failure::uninitialized;
            return value;
        }

        constant_value& slot(const constant_pointer& p) {
            auto& slots = write(p.storage).elements;
            if (p.offset >= slots.size()) throw failure::operation;
            return slots[p.offset];
        }

        void release(const constant_pointer& p, std::size_t count) {
            if (p.offset || !is_pointer(p.storage->allocation) || count != p.storage->elements.size()) throw failure::operation;
            write(p.storage).elements.clear();
        }

        // Move in the direction that leaves each destination uninitialized.
        // Clearing the source also prevents a stale handle surviving in spare
        // capacity and being published as part of the allocation graph.
        void relocate_slots(const constant_pointer& dst, const constant_pointer& src, std::size_t count, bool disjoint, std::size_t& steps) {
            if (count > steps) throw failure::limit;
            steps -= count;
            auto& to = write(dst.storage).elements;
            auto& from = write(src.storage).elements;
            if (src.storage->allocation != dst.storage->allocation || !is_pointer(src.storage->allocation) ||
                src.offset > from.size() || count > from.size() - src.offset ||
                dst.offset > to.size() || count > to.size() - dst.offset) throw failure::operation;
            const bool overlap = src.storage == dst.storage && dst.offset < src.offset + count && src.offset < dst.offset + count;
            if (disjoint && overlap) throw failure::operation;
            if (src == dst) return;
            for (std::size_t i = 0; i < count; ++i) {
                const auto offset = overlap && dst.offset > src.offset ? count - 1 - i : i;
                auto& source = from[src.offset + offset];
                auto& target = to[dst.offset + offset];
                if (std::holds_alternative<std::monostate>(source)) throw failure::uninitialized;
                if (!std::holds_alternative<std::monostate>(target)) throw failure::operation;
                target = std::exchange(source, constant_value{});
            }
        }

        constant_value storage_call(const compilation_context& context, const function_symbol& fn, storage_primitive operation, const auto& argument, std::size_t& steps) {
            if (operation == storage_primitive::relocate) {
                const auto count = constant_count(argument(2));
                if (count) relocate_slots(pointer(argument(0)), pointer(argument(1)), count, std::get<bool>(argument(3)), steps);
                return {};
            }
            if (operation == storage_primitive::aligned) {
                const auto p = pointer(argument(0));
                return p.storage->allocation == std::get<parameter_symbol>(context[fn.parameters.front()].value).type;
            }
            if (operation == storage_primitive::allocate || operation == storage_primitive::try_allocate) {
                const auto count = constant_count(argument(1));
                if (!count) return static_address{};
                return constant_pointer{allocate(fn.return_type, count)};
            }
            if (operation == storage_primitive::deallocate && argument(1) == constant_value{static_address{}} && !constant_count(argument(2))) return {};
            const auto p = pointer(argument(1));
            const auto type = std::get<parameter_symbol>(context[fn.parameters[1]].value).type;
            if (p.storage->allocation != type) throw failure::operation;
            if (operation == storage_primitive::deallocate) release(p, constant_count(argument(2)));
            else {
                auto& item = slot(p);
                const bool start = operation == storage_primitive::construct_at;
                if (std::holds_alternative<std::monostate>(item) != start) throw failure::operation;
                item = start ? argument(2) : constant_value{};
            }
            return {};
        }
    };
}
