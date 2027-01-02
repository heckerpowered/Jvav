#pragma once

#include <code_analysis/parser/syntax_tree.h>

#include <bit>
#include <charconv>
#include <cstdint>
#include <functional>
#include <string_view>

namespace mamba {
    // error propagates a failed type lookup. It is never a source-level type.
    enum class type_symbol : std::size_t { integer, boolean, string, real, void_type, register_value, machine_operand, null_pointer, char8, char16, char32,
        string16, string32, string_view, string16_view, string32_view, single, reflection, byte_type, exception_type,
        reflected_type, reflected_field, reflected_method, reflected_constructor, reflected_parameter, reflected_function, reflected_lifetime, error };

    // Opaque element types of compile-time collections. They have no source
    // spelling and no conversion to an integer, address or runtime object.
    constexpr bool is_descriptor(type_symbol type) {
        return type >= type_symbol::reflected_type && type <= type_symbol::reflected_lifetime;
    }

    constexpr bool is_floating(type_symbol type) {
        return type == type_symbol::single || type == type_symbol::real;
    }

    // Match LLVM IntegerType even in the standalone front end and LSP.
    // The native emitter checks this against the linked LLVM headers.
    constexpr unsigned max_integer_width = 1u << 23;
    constexpr std::size_t integer_base = static_cast<std::size_t>(type_symbol::error) + 1;
    constexpr std::size_t first_enum_type = integer_base + 2 * max_integer_width;
    // The upper byte counts array dimensions. Length belongs to each array
    // value, so inferred types are independent of declaration and file order.
    constexpr std::size_t array_dimension = std::size_t{1} << (sizeof(std::size_t) * 8 - 8);
    // Architecture records have nominal identities outside the ordinary enum index.
    constexpr std::size_t first_machine_record = array_dimension / 2;

    // Reserve a separate range above machine records for an optional
    // enclosing inline storage. T?[N] and T[N]? have different layouts.
    constexpr std::size_t optional_tag = first_machine_record + first_machine_record / 2;
    constexpr std::size_t optional_fixed_tag = optional_tag - first_machine_record / 4;
    constexpr bool is_optional(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        return id >= optional_fixed_tag && id < array_dimension;
    }
    constexpr bool is_array_type(type_symbol type) { return static_cast<std::size_t>(type) >= array_dimension; }
    constexpr bool has_array_storage(type_symbol type) { return is_array_type(type) || is_optional(type); }
    constexpr type_symbol array_of(type_symbol element) { return static_cast<type_symbol>(static_cast<std::size_t>(element) + array_dimension); }
    constexpr unsigned array_rank(type_symbol type) { return static_cast<std::size_t>(type) / array_dimension; }
    constexpr bool is_string_view(type_symbol type) {
        return type == type_symbol::string_view || type == type_symbol::string16_view || type == type_symbol::string32_view;
    }
    constexpr bool is_text(type_symbol type) {
        return type == type_symbol::string || type == type_symbol::string16 || type == type_symbol::string32 || is_string_view(type);
    }
    constexpr type_symbol owning_string(type_symbol type) {
        if (type == type_symbol::string16_view) return type_symbol::string16;
        if (type == type_symbol::string32_view) return type_symbol::string32;
        return type == type_symbol::string_view ? type_symbol::string : type;
    }
    constexpr type_symbol text_view(type_symbol type) {
        if (type == type_symbol::string16) return type_symbol::string16_view;
        if (type == type_symbol::string32) return type_symbol::string32_view;
        return type == type_symbol::string ? type_symbol::string_view : type;
    }
    constexpr type_symbol text_unit(type_symbol type) {
        if (owning_string(type) == type_symbol::string16) return type_symbol::char16;
        if (owning_string(type) == type_symbol::string32) return type_symbol::char32;
        return type_symbol::char8;
    }
    constexpr std::size_t first_class_type = std::size_t{7} << 28;
    constexpr bool is_class_type(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        return id >= first_class_type && id < (std::size_t{1} << 31);
    }
    constexpr bool is_reference_type(type_symbol type) { return (is_text(type) && !is_string_view(type)) || has_array_storage(type) || is_class_type(type); }

    constexpr type_symbol integer_type(unsigned width, bool unsigned_value = false) {
        if (!width || width > max_integer_width) return type_symbol::error;
        if (!unsigned_value && width == 32) return type_symbol::integer;
        return static_cast<type_symbol>(integer_base + 2 * (width - 1) + unsigned_value);
    }

    // Compact, structural type IDs keep independently bound files comparable.
    // Each '*' appends two qualifier bits. The leading base-four digit
    // identifies the base type table. All pointers address value slots.
    constexpr std::size_t class_pointer_chain = 2;
    constexpr std::size_t enum_pointer_chain = 3;
    // Ordinary pointers fit in 32 bits. Wider integers need a separate
    // 24-bit width/sign index so they cannot alias record or function slots.
    constexpr std::size_t pointer_tag = std::size_t{1} << 31;
    constexpr std::size_t first_function_type = pointer_tag / 8 * 5;
    // Distinct values have nominal IDs even inside structural types. Only
    // the declaring compilation maps these IDs to numeric representations.
    constexpr std::size_t first_distinct_type = pointer_tag / 2;
    constexpr bool is_distinct_type(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        return id >= first_distinct_type && id < first_function_type;
    }
    constexpr type_symbol distinct_type(std::size_t index) { return static_cast<type_symbol>(first_distinct_type + index); }
    constexpr std::size_t distinct_index(type_symbol type) { return static_cast<std::size_t>(type) - first_distinct_type; }
    constexpr std::size_t first_struct_type = pointer_tag / 4 * 3;
    // Slot zero in every native type table describes the built-in type `object`.
    // Pointer conversions can recognize it independently of user declarations.
    constexpr type_symbol object_type = static_cast<type_symbol>(first_struct_type);
    static_assert(first_enum_type < first_distinct_type && first_distinct_type < first_function_type);
    constexpr std::size_t compact_struct_base = static_cast<std::size_t>(integer_type(64, true)) + 1;
    constexpr std::size_t compact_function_base = std::size_t{7} << 15;
    constexpr std::size_t fixed_tag = first_machine_record / 2;
    constexpr unsigned compact_base_bits = 18;
    // The two nominal tables share the compact pointer digit for enums.
    constexpr std::size_t distinct_pointer_base = std::size_t{1} << (compact_base_bits - 1);
    constexpr unsigned wide_base_bits = std::bit_width(2 * max_integer_width - 1);
    constexpr unsigned max_pointer_depth = 6;
    constexpr unsigned wide_pointer_bits = wide_base_bits + 2 * max_pointer_depth + 1;
    constexpr std::size_t wide_pointer_tag = std::size_t{1} << wide_pointer_bits;
    constexpr std::size_t wide_fixed_tag = fixed_tag / 2;
    constexpr std::size_t optional_unit = wide_pointer_tag * 2;
    constexpr std::size_t wrapped_fixed_tag = wide_fixed_tag / 2;
    constexpr std::size_t wide_wrapped_fixed_tag = wrapped_fixed_tag / 2;
    constexpr unsigned fixed_suffix_bits = 6;
    static_assert(optional_unit < wide_wrapped_fixed_tag);
    constexpr type_symbol usize_type = integer_type(sizeof(void*) * 8, true);
    constexpr type_symbol isize_type = integer_type(sizeof(void*) * 8);
    constexpr bool is_pointer(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        return id >= pointer_tag && id < wide_wrapped_fixed_tag;
    }
    constexpr bool is_fixed_array(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        return id >= wide_wrapped_fixed_tag && id < first_machine_record;
    }
    constexpr bool is_native_type(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        return id >= first_struct_type && id < pointer_tag;
    }
    constexpr bool is_function_pointer(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        return id >= first_function_type && id < first_struct_type;
    }
    constexpr bool is_struct_type(type_symbol type) {
        return is_native_type(type) && !is_class_type(type);
    }
    constexpr bool native_memory(type_symbol type) {
        return is_native_type(type) || is_function_pointer(type) || is_pointer(type) || is_fixed_array(type) || type == type_symbol::null_pointer;
    }
    // Store the same optional suffix as optional_of, with a final delimiter
    // marking any outer [] dimensions. Simple elements keep the full extent.
    constexpr type_symbol fixed_array_of(type_symbol element, std::size_t count) {
        const auto id = static_cast<std::size_t>(element);
        const auto rank = array_rank(element);
        const auto item = id % array_dimension;
        if (item >= optional_unit && item < optional_tag) return type_symbol::error;
        const auto base = item % optional_unit;
        const bool wide = base >= wide_pointer_tag;
        auto tag = wide ? wide_fixed_tag : fixed_tag;
        unsigned bits = wide ? wide_pointer_bits : 32;
        auto payload = base & ((std::size_t{1} << bits) - 1);
        if (has_array_storage(element)) {
            const auto inner = item >= optional_tag ? (item - optional_tag) / optional_unit + 1 : 0;
            if (rank >= fixed_suffix_bits || std::bit_width(inner) + rank >= fixed_suffix_bits) return type_symbol::error;
            const auto suffix = (2 * inner + 1) << rank;
            tag = wide ? wide_wrapped_fixed_tag : wrapped_fixed_tag;
            payload |= suffix << bits;
            bits += fixed_suffix_bits;
        }
        if (!count || count >= (tag >> bits)) return type_symbol::error;
        return static_cast<type_symbol>(tag | (count << bits) | payload);
    }
    constexpr std::size_t fixed_length(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        if (id >= fixed_tag) return (id - fixed_tag) >> 32;
        if (id >= wide_fixed_tag) return (id - wide_fixed_tag) >> wide_pointer_bits;
        if (id >= wrapped_fixed_tag) return (id - wrapped_fixed_tag) >> (32 + fixed_suffix_bits);
        return (id - wide_wrapped_fixed_tag) >> (wide_pointer_bits + fixed_suffix_bits);
    }
    constexpr type_symbol fixed_element(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        const bool wide = id < wrapped_fixed_tag || (id >= wide_fixed_tag && id < fixed_tag);
        const auto bits = wide ? wide_pointer_bits : 32;
        const auto base = (wide ? wide_pointer_tag : 0) | (id & ((std::size_t{1} << bits) - 1));
        if (id >= wide_fixed_tag) return static_cast<type_symbol>(base);
        const auto suffix = (id >> bits) & ((1u << fixed_suffix_bits) - 1);
        const auto rank = std::countr_zero(suffix);
        const auto inner = suffix >> (rank + 1);
        return static_cast<type_symbol>(base + rank * array_dimension + (inner ? optional_tag + (inner - 1) * optional_unit : 0));
    }
    // Wide integer pointer chains start with 1 in base four. Between
    // lengths five and six the leading digit 2 or 3 is available to encode
    // pointers to arrays and optionals without losing the outer qualifiers.
    constexpr auto wrapped_pointer_range = wide_pointer_tag / 4;
    constexpr auto wrapped_pointer_tag = wide_pointer_tag + wrapped_pointer_range;
    constexpr bool wrapped_pointer(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        return id >= wrapped_pointer_tag && id < wrapped_pointer_tag + wrapped_pointer_range;
    }
    constexpr type_symbol wrapped_pointee(std::size_t code);
    constexpr unsigned qualifiers(type_symbol type) {
        if (wrapped_pointer(type)) return static_cast<unsigned>(type) & 3;
        const auto id = static_cast<std::size_t>(type);
        return (id >> (id >= wide_pointer_tag ? wide_base_bits : compact_base_bits)) & 3;
    }
    constexpr bool points_to_const(type_symbol type) { return qualifiers(type) & 1; }
    constexpr bool points_to_volatile(type_symbol type) { return qualifiers(type) & 2; }
    constexpr type_symbol pointee(type_symbol type) {
        const auto id = static_cast<std::size_t>(type);
        if (wrapped_pointer(type)) return wrapped_pointee((id - wrapped_pointer_tag) >> 2);
        const bool wide = id >= wide_pointer_tag;
        const auto tag = wide ? wide_pointer_tag : pointer_tag;
        const auto bits = wide ? wide_base_bits : compact_base_bits;
        const auto chain = (id - tag) >> (bits + 2);
        const auto base = id & ((1u << bits) - 1);
        if (chain == enum_pointer_chain) {
            if (base >= distinct_pointer_base) return distinct_type(base - distinct_pointer_base);
            return static_cast<type_symbol>(first_enum_type + base);
        }
        if (chain == class_pointer_chain) return static_cast<type_symbol>(first_class_type + base);
        if (chain != 1) return static_cast<type_symbol>(tag | base | (chain << bits));
        if (wide) return static_cast<type_symbol>(integer_base + base);
        // Compact IDs above the addressable scalars denote records or function slots.
        if (base >= compact_function_base) return static_cast<type_symbol>(first_function_type + (base - compact_function_base));
        return static_cast<type_symbol>(base < compact_struct_base ? base : first_struct_type + (base - compact_struct_base));
    }

    constexpr bool is_struct_pointer(type_symbol type) { return is_pointer(type) && is_struct_type(pointee(type)); }
    constexpr bool is_enum_type(type_symbol type) { return static_cast<std::size_t>(type) >= first_enum_type && static_cast<std::size_t>(type) < first_distinct_type; }
    constexpr bool is_machine_record(type_symbol type) { return static_cast<std::size_t>(type) >= first_machine_record && !has_array_storage(type); }
    constexpr bool is_character(type_symbol type) {
        return type == type_symbol::char8 || type == type_symbol::char16 || type == type_symbol::char32;
    }
    constexpr bool is_byte_storage(type_symbol type) {
        return type == type_symbol::byte_type || type == integer_type(8, true);
    }
    // Only the immediate storage element can change. In particular this
    // does not make pointer slots or unrelated one-byte types interchangeable.
    constexpr bool compatible_storage_element(type_symbol from, type_symbol to) {
        return from == to || (is_byte_storage(from) && is_byte_storage(to));
    }
    constexpr bool is_integer(type_symbol type) {
        return type == type_symbol::integer || type == type_symbol::byte_type || is_character(type) || (type > type_symbol::error && static_cast<std::size_t>(type) < first_enum_type);
    }
    // A fixed array uses one of four consecutive high bits as a tag. Move
    // its index to the low bits and keep the length and element unchanged.
    // Bit zero distinguishes this first layer from later ? / [] suffixes.
    constexpr type_symbol optional_fixed(type_symbol type) {
        const auto item = static_cast<std::size_t>(type) % array_dimension;
        constexpr auto limit = optional_tag - optional_fixed_tag;
        std::size_t encoded;
        if (item < first_machine_record) {
            const auto tag = std::bit_floor(item);
            const auto kind = std::countr_zero(tag) - std::countr_zero(wide_wrapped_fixed_tag);
            if (item - tag >= (limit >> 3)) return type_symbol::error;
            encoded = ((item - tag) << 3) | (static_cast<std::size_t>(kind) << 1);
        } else {
            const auto shift = array_rank(type) + 1;
            const auto inner = 2 * (item - optional_fixed_tag) + 1;
            if (shift >= std::bit_width(limit) || inner >= (limit >> shift)) return type_symbol::error;
            encoded = (inner << shift) | 1;
        }
        return static_cast<type_symbol>(optional_fixed_tag + encoded);
    }
    // Preserve the compact ID of T? and use the spare bits above the widest
    // pointer for nested suffixes. Append one bit for '?' and a zero per
    // enclosed array dimension, storing the nonzero suffix code minus one.
    constexpr type_symbol optional_of(type_symbol type) {
        const auto rank = array_rank(type);
        const auto item = static_cast<std::size_t>(type) % array_dimension;
        if (is_fixed_array(type) || (item >= optional_fixed_tag && item < optional_tag)) return optional_fixed(type);
        const auto base = static_cast<type_symbol>(item % optional_unit);
        if (item >= optional_unit && item < optional_tag) return type_symbol::error;
        if (!is_integer(base) && !is_distinct_type(base) && !is_enum_type(base) && !is_floating(base) && !is_native_type(base) &&
            !is_pointer(base) && !is_function_pointer(base) && !is_text(base) && !is_descriptor(base) && base != type_symbol::boolean && base != type_symbol::exception_type)
            return type_symbol::error;
        const auto inner = item >= optional_tag ? (item - optional_tag) / optional_unit + 1 : 0;
        constexpr auto capacity = (array_dimension - optional_tag) / optional_unit;
        if (rank >= std::bit_width(capacity) || (inner * 2 + 1) > (capacity >> rank)) return type_symbol::error;
        const auto suffix = (inner * 2 + 1) << rank;
        return static_cast<type_symbol>(optional_tag + (suffix - 1) * optional_unit + static_cast<std::size_t>(base));
    }
    constexpr type_symbol element_type(type_symbol array) {
        const auto id = static_cast<std::size_t>(array);
        if (!is_optional(array)) return static_cast<type_symbol>(id - array_dimension);
        if (id < optional_tag) {
            const auto encoded = id - optional_fixed_tag;
            if (!(encoded & 1)) {
                const auto tag = wide_wrapped_fixed_tag << ((encoded >> 1) & 3);
                return static_cast<type_symbol>(tag | (encoded >> 3));
            }
            const auto rank = std::countr_zero(encoded >> 1);
            return static_cast<type_symbol>(optional_fixed_tag + (encoded >> (rank + 2)) + rank * array_dimension);
        }
        const auto suffix = (id - optional_tag) / optional_unit + 1;
        const auto rank = std::countr_zero(suffix);
        const auto inner = suffix >> (rank + 1);
        return static_cast<type_symbol>(id % optional_unit + rank * array_dimension +
            (inner ? optional_tag + (inner - 1) * optional_unit : 0));
    }
    constexpr bool nullable_pointer(type_symbol type) {
        return is_pointer(type) || is_function_pointer(type);
    }
    // Fallback unwraps exactly one optional layer. A raw pointer keeps its type.
    constexpr type_symbol fallback_type(type_symbol left) {
        if (is_optional(left)) return element_type(left);
        return nullable_pointer(left) ? left : type_symbol::error;
    }
    // Native owning handles reserve a representation for absence. Other
    // payloads (including raw pointers) need an independent presence bit.
    constexpr type_symbol optional_base(type_symbol type) {
        while (is_optional(type)) type = element_type(type);
        return type;
    }
    // A fixed array contributes its element's layout dependencies. A
    // dynamically sized array contributes just the owning handle.
    constexpr type_symbol inline_element(type_symbol type) {
        type = optional_base(type);
        return is_fixed_array(type) ? optional_base(fixed_element(type)) : type;
    }
    constexpr bool owns_handle(type_symbol type) {
        return is_reference_type(optional_base(type));
    }
    constexpr bool inline_optional(type_symbol type) {
        return is_optional(type) && !owns_handle(type);
    }
    constexpr bool contains_string_view(type_symbol type) {
        while (has_array_storage(type)) type = element_type(type);
        return is_string_view(type);
    }
    constexpr unsigned integer_width(type_symbol type) {
        if (type == type_symbol::byte_type || type == type_symbol::char8) return 8;
        if (type == type_symbol::char16) return 16;
        if (type == type_symbol::char32 || type == type_symbol::integer) return 32;
        if (!is_integer(type)) return 0;
        return 1 + (static_cast<std::size_t>(type) - integer_base) / 2;
    }
    constexpr bool scalar_array_element(type_symbol type) {
        return is_integer(type) || is_floating(type) || type == type_symbol::boolean;
    }
    constexpr bool is_unsigned_integer(type_symbol type) {
        if (type == type_symbol::byte_type || is_character(type)) return true;
        return type > type_symbol::error && static_cast<std::size_t>(type) < first_enum_type && (static_cast<std::size_t>(type) - integer_base) % 2;
    }

    // Range and contract operands store a sign and a 64-bit magnitude.
    // Form the unsigned maximum without ever shifting by the full width.
    [[nodiscard]] constexpr std::optional<decimal_bound> integer_limit(type_symbol type, std::string_view member) {
        const auto width = integer_width(type);
        if (!width || width > 64) return {};
        const auto high_bit = std::uint64_t{ 1 } << (width - 1);
        const bool unsigned_value = is_unsigned_integer(type);
        if (member == "min_value") return decimal_bound{ unsigned_value ? 0 : high_bit, !unsigned_value };
        if (member == "max_value") return decimal_bound{ unsigned_value ? high_bit | (high_bit - 1) : high_bit - 1, false };
        return {};
    }

    constexpr bool has_native_scalar_layout(type_symbol type) {
        const auto bits = integer_width(type);
        return is_pointer(type) || is_function_pointer(type) || is_floating(type) || bits == 8 || bits == 16 || bits == 32 || bits == 64;
    }
    constexpr bool has_layout(type_symbol type) {
        return is_integer(type) || is_distinct_type(type) || has_native_scalar_layout(type);
    }
    // Signature components follow Jvav value semantics. Capture storage and
    // foreign callback compatibility are checked at their own boundaries.
    constexpr bool function_value_type(type_symbol type) {
        type = optional_base(type);
        return has_layout(type) || is_enum_type(type) || is_native_type(type) || is_text(type) || is_array_type(type) ||
            is_descriptor(type) || type == type_symbol::boolean || type == type_symbol::exception_type;
    }
    // Match LLVM's i8, i16, i32, i64 and i128 ABI alignments. Larger
    // integers retain i128 alignment even when they span several units.
    constexpr std::size_t integer_alignment(type_symbol type) {
        const auto bits = integer_width(type);
        return bits > 64 ? 16 : std::bit_ceil((bits + 7) / 8);
    }
    constexpr std::size_t stride(type_symbol type) {
        if (is_pointer(type) || is_function_pointer(type)) return sizeof(void*);
        if (type == type_symbol::single) return sizeof(float);
        if (type == type_symbol::real) return sizeof(double);
        const auto alignment = integer_alignment(type);
        return ((integer_width(type) + 7) / 8 + alignment - 1) & ~(alignment - 1);
    }
    constexpr type_symbol pointer_to(type_symbol type, unsigned cv = 0);

    // A compact base with its table digit occupies 20 bits. Encode each
    // enclosing [] as 0, ? as 01, and * as qq11 (qq are the qualifiers).
    constexpr auto wrapped_base_marker = std::size_t{1} << (compact_base_bits + 2);
    // Table digit zero reserves a longer base for arbitrary-width integers.
    constexpr auto wrapped_integer_marker = std::size_t{1} << (wide_base_bits + 2);
    constexpr std::size_t wrapped_code(type_symbol type) {
        if (has_array_storage(type) || is_pointer(type)) {
            const bool pointer = is_pointer(type);
            const auto inner = wrapped_code(pointer ? pointee(type) : element_type(type));
            if (!inner || inner >= wrapped_pointer_range) return 0;
            if (pointer) return (inner << 4) | (qualifiers(type) << 2) | 3;
            return is_optional(type) ? (inner << 2) | 1 : inner << 1;
        }
        if (integer_width(type) > 64)
            return wrapped_integer_marker | (static_cast<std::size_t>(type) - integer_base);
        const auto base = pointer_to(type);
        if (base == type_symbol::error) return 0;
        const auto bits = static_cast<std::size_t>(base) - pointer_tag;
        return wrapped_base_marker | ((bits >> 2) & (3u << compact_base_bits)) | (bits & ((1u << compact_base_bits) - 1));
    }
    constexpr type_symbol wrapped_pointee(std::size_t code) {
        if (code >= wrapped_integer_marker && code < wrapped_integer_marker + (std::size_t{1} << wide_base_bits))
            return static_cast<type_symbol>(integer_base + (code - wrapped_integer_marker));
        if (code < wrapped_base_marker * 2) {
            const auto base = code & ((1u << compact_base_bits) - 1);
            const auto chain = code & (3u << compact_base_bits);
            return pointee(static_cast<type_symbol>(pointer_tag | (chain << 2) | base));
        }
        if (!(code & 1)) return array_of(wrapped_pointee(code >> 1));
        if (!(code & 2)) return optional_of(wrapped_pointee(code >> 2));
        return pointer_to(wrapped_pointee(code >> 4), (code >> 2) & 3);
    }

    constexpr type_symbol pointer_to(type_symbol type, unsigned cv) {
        if (has_array_storage(type) || wrapped_pointer(type)) {
            const auto code = wrapped_code(type);
            if (!code || code >= wrapped_pointer_range / 4) return type_symbol::error;
            return static_cast<type_symbol>(wrapped_pointer_tag | (code << 2) | cv);
        }
        auto id = static_cast<std::size_t>(type);
        if (is_class_type(type)) {
            id -= first_class_type;
            if (id >= (1u << compact_base_bits)) return type_symbol::error;
        } else if (is_enum_type(type) || is_distinct_type(type)) {
            id -= is_enum_type(type) ? first_enum_type : first_distinct_type;
            if (id >= distinct_pointer_base) return type_symbol::error;
            if (is_distinct_type(type)) id += distinct_pointer_base;
        } else if (is_struct_type(type)) {
            id = compact_struct_base + (id - first_struct_type);
            if (id >= compact_function_base) return type_symbol::error;
        } else if (is_function_pointer(type)) {
            id = compact_function_base + (id - first_function_type);
            if (id >= (1u << compact_base_bits)) return type_symbol::error;
        } else if (!has_layout(type) && type != type_symbol::void_type && type != type_symbol::boolean && type != type_symbol::exception_type &&
                   !owns_handle(type) && !is_descriptor(type)) return type_symbol::error;
        const bool wide = id >= wide_pointer_tag || integer_width(type) > 64;
        const auto tag = wide ? wide_pointer_tag : pointer_tag;
        const auto bits = wide ? wide_base_bits : compact_base_bits;
        const auto chain = is_pointer(type) ? (id - tag) >> bits :
            is_class_type(type) ? class_pointer_chain : (is_enum_type(type) || is_distinct_type(type)) ? enum_pointer_chain : 1;
        // Leave the tag bit clear when appending the next qualifier pair.
        if (chain >= (tag >> (bits + 2))) return type_symbol::error;
        if (wide && !is_pointer(type)) {
            id -= integer_base;
            if (id >= (1u << bits)) return type_symbol::error;
        }
        return static_cast<type_symbol>(tag | (id & ((1u << bits) - 1)) | ((chain * 4 + cv) << bits));
    }

    // Owned slots store the value representation, never the referenced payload.
    constexpr type_symbol owned_slot_type(type_symbol type) {
        if (contains_string_view(type)) return type_symbol::error;
        return owns_handle(type) ? pointer_to(type_symbol::void_type) : type;
    }

    // Operand encoding of the portable fence instruction.
    enum class fence_order : std::int32_t { relaxed, acquire, release, acquire_release, sequentially_consistent };

    struct builtin_type {
        std::string_view name;
        type_symbol type;
    };

    inline constexpr builtin_type builtin_types[] = {
        { "exception", type_symbol::exception_type },
        { "int", type_symbol::integer },
        { "int8", integer_type(8) },
        { "int16", integer_type(16) },
        { "int32", integer_type(32) },
        { "int64", integer_type(64) },
        { "uint8", integer_type(8, true) },
        { "uint16", integer_type(16, true) },
        { "uint32", integer_type(32, true) },
        { "uint64", integer_type(64, true) },
        { "byte", type_symbol::byte_type },
        { "char8", type_symbol::char8 },
        { "char16", type_symbol::char16 },
        { "char32", type_symbol::char32 },
        { "char", type_symbol::char8 },
        { "usize", usize_type },
        { "isize", isize_type },
        { "uintptr", usize_type },
        { "bool", type_symbol::boolean },
        { "string", type_symbol::string },
        { "string8", type_symbol::string },
        { "string16", type_symbol::string16 },
        { "string32", type_symbol::string32 },
        { "string_view", type_symbol::string_view },
        { "string8_view", type_symbol::string_view },
        { "string16_view", type_symbol::string16_view },
        { "string32_view", type_symbol::string32_view },
        { "float", type_symbol::single },
        { "double", type_symbol::real },
        { "void", type_symbol::void_type },
        { "never", type_symbol::void_type }
    };

    [[nodiscard]] constexpr type_symbol lookup_type(std::string_view name) noexcept {
        for (const auto& builtin : builtin_types) {
            if (builtin.name == name) {
                return builtin.type;
            }
        }
        const bool unsigned_value = name.starts_with("ubitint(");
        if ((!unsigned_value && !name.starts_with("bitint(")) || !name.ends_with(')')) return type_symbol::error;
        name.remove_prefix(unsigned_value ? 8 : 7);
        name.remove_suffix(1);
        unsigned bits = 0;
        const auto end = name.data() + name.size();
        const auto parsed = std::from_chars(name.data(), end, bits);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return type_symbol::error;
        return integer_type(bits, unsigned_value);
    }

    [[nodiscard]] type_symbol storage_type(std::string_view name,
        const std::function<type_symbol(std::string_view)>& resolve_base = lookup_type);

    [[nodiscard]] inline type_symbol type_of(const literal_expression& literal) noexcept {
        if (const auto* c = std::get_if<character_value>(&literal.value))
            return c->width == 8 ? type_symbol::char8 : c->width == 16 ? type_symbol::char16 : type_symbol::char32;
        if (std::holds_alternative<std::uint64_t>(literal.value) || std::holds_alternative<wide_integer_literal>(literal.value)) return type_symbol::integer;
        if (std::holds_alternative<float>(literal.value)) return type_symbol::single;
        if (std::holds_alternative<double>(literal.value)) return type_symbol::real;
        if (std::holds_alternative<bool>(literal.value)) return type_symbol::boolean;
        if (literal.string_width == 16) return type_symbol::string16;
        if (literal.string_width == 32) return type_symbol::string32;
        return type_symbol::string;
    }
} // namespace mamba
