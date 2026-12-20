#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

namespace mamba::machine {
    enum class object_format : unsigned { macho = 0, elf = 1, coff = 2 };

    struct relocation {
        unsigned offset; // Byte offset of the four-byte field within this function.
        std::string symbol;
        unsigned type; // Native relocation number for the selected format and machine.
        bool pc_relative = true; // ELF and COFF encode this choice in the type.
    };

    struct function_image {
        std::string name;
        std::string bytes;
        std::vector<relocation> relocations;
        bool exported = true; // A false value limits the definition to this object file.
        // One local function may run at module startup. Supply the target's
        // absolute 64-bit relocation number for its initializer pointer.
        std::optional<unsigned> initializer_relocation{};
    };

    struct data_image {
        std::string name; // Local to this object file.
        std::string bytes; // Nonempty contents, including any required terminator.
        unsigned alignment = 1; // Power of two in bytes, up to 8192 for COFF.
        bool writable = false;
    };

    // Pass the native Mach-O CPU type, ELF e_machine or COFF Machine value.
    // The caller supplies the target's instruction bytes and relocation numbers.
    // One little-endian code section holds functions at four-byte boundaries.
    // Each code relocation names the target of an aligned four-byte field with zero
    // addend. Read-only and writable data occupy separate sections.
    // Use undecorated symbol names throughout. Mach-O targets macOS 11 or
    // later and adds a leading underscore to each symbol.
    // References without a definition in this image are resolved by the linker.
    // Invalid inputs and fields too large for the format throw std::invalid_argument.
    [[nodiscard]] std::string write_object(object_format format, unsigned machine_id, std::span<const function_image> functions, std::span<const data_image> data = {});
    // Library filenames follow the same rules as extern import declarations.
    [[nodiscard]] std::string write_object(object_format format, unsigned machine_id, std::span<const function_image> functions,
        std::span<const data_image> data, std::span<const std::string> libraries);
}
