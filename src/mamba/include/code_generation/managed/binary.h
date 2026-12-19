#pragma once

#include <code_generation/managed/module.h>

#include <bit>
#include <cstdint>
#include <utility>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace mamba::managed {
    // A range failure is translated to a localized format-limit diagnostic
    // at the public API boundary. Never truncate a count, offset or index.
    inline void require_size(bool fits) {
        if (!fits) throw std::length_error("managed format limit");
    }

    template<std::endian Order>
    struct binary {
        std::string bytes;

        std::size_t size() const { return bytes.size(); }
        void append(std::string_view data) { bytes.append(data); }
        void zeros(std::size_t count) { bytes.append(count, '\0'); }
        void align(std::size_t alignment) { zeros((alignment - size() % alignment) % alignment); }

        void u1(std::uint8_t value) { bytes.push_back(static_cast<char>(value)); }
        void u2(std::size_t value) {
            require_size(value <= UINT16_MAX);
            integer(static_cast<std::uint16_t>(value));
        }
        void u4(std::size_t value) {
            require_size(value <= UINT32_MAX);
            integer(static_cast<std::uint32_t>(value));
        }
        void u8(std::uint64_t value) { integer(value); }

        template<typename T>
        void patch(std::size_t offset, T value) {
            value = ordered(value);
            bytes.replace(offset, sizeof(value), reinterpret_cast<const char*>(&value), sizeof(value));
        }

        void patch_u4(std::size_t offset, std::uint32_t value) { patch(offset, value); }

    private:
        template<typename T>
        static T ordered(T value) {
            if constexpr (Order == std::endian::native) return value;
            return std::byteswap(value);
        }

        template<typename T>
        void integer(T value) {
            value = ordered(value);
            bytes.append(reinterpret_cast<const char*>(&value), sizeof(value));
        }
    };

    enum class branch_origin { opcode, next_instruction };

    template<std::endian Order, branch_origin Origin>
    struct method_body : binary<Order> {
        explicit method_body(std::size_t label_count) : positions(label_count, std::string::npos) {}

        void mark(std::size_t label) { positions.at(label) = this->size(); }

        void emit_opcode(std::uint16_t encoding) {
            // CIL's FE and the JVM's wide prefix precede the opcode on both hosts.
            if (encoding > UINT8_MAX) this->u1(encoding >> 8);
            this->u1(encoding);
        }

        void displacement(std::size_t label, std::size_t origin, const branch_target* source = nullptr) {
            branches.push_back({ this->size(), label, origin, source });
            this->zeros(source ? source->width : 4);
        }

        // JVM displacements start at the opcode, CIL displacements at the
        // following instruction. Resolve only after every label has an offset.
        void branch(std::uint8_t op, std::size_t label, const branch_target* source = nullptr) {
            const auto start = this->size();
            const auto width = source ? source->width : 4;
            this->u1(op);
            displacement(label, Origin == branch_origin::opcode ? start : this->size() + width, source);
        }

        void resolve() {
            require_size(this->size() <= INT32_MAX);
            for (const auto& [position, label, origin, source] : branches) {
                const auto target = positions.at(label);
                if (target == std::string::npos) throw std::logic_error("unbound branch label");
                const auto distance = static_cast<std::int64_t>(target) - static_cast<std::int64_t>(origin);
                if (source && source->width == 1) {
                    if (!std::in_range<std::int8_t>(distance)) throw branch_limit(*source);
                    this->patch(position, static_cast<std::uint8_t>(distance));
                } else if (source && source->width == 2) {
                    if (!std::in_range<std::int16_t>(distance)) throw branch_limit(*source);
                    this->patch(position, static_cast<std::uint16_t>(distance));
                } else this->patch_u4(position, static_cast<std::uint32_t>(distance));
            }
        }

    private:
        std::vector<std::size_t> positions;
        struct fixup { std::size_t position, label, origin; const branch_target* source; };
        std::vector<fixup> branches;
    };
} // namespace mamba::managed
