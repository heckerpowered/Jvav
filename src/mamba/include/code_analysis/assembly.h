#pragma once

#include <code_analysis/parser/syntax_tree.h>
#include <language_pack.h>

#include <span>

namespace mamba {
    struct compilation_context;
    struct symbol;
    struct symbol_id;

    // The Jvav name is an identifier. The mnemonic retains target punctuation.
    // Native operands are checked by the target encoder, not inferred from one
    // arbitrary spelling out of the several forms of an instruction.
    struct assembly_opcode {
        instruction_set target;
        std::string_view name, mnemonic;
        std::optional<message_id<0>> restriction;
        std::string_view opcode{}, operands{}, kind{}, operand_type{}, flow{}, pop{}, push{};
    };

    struct assembly_register {
        std::string_view name, role;
    };

    inline constexpr std::string_view register_operand_name = "register_of";
    // Zero means this instruction or value cannot use a compiler-allocated register.
    [[nodiscard]] std::size_t register_operand_count(instruction_set target, std::string_view mnemonic);
    [[nodiscard]] unsigned register_operand_width(const symbol& value, std::string_view mnemonic);

    enum class instruction_storage { argument, local, jvm_slot, global };

    struct instruction_slot {
        instruction_storage storage;
        std::string_view name; // Empty for an implicit or numeric slot.
        bool written;
    };

    [[nodiscard]] std::optional<instruction_slot> referenced_slot(instruction_set target, const assembly_instruction& instruction);
    [[nodiscard]] std::span<const assembly_register> assembly_registers(instruction_set target);
    [[nodiscard]] const assembly_register* find_register(instruction_set target, std::string_view name);
    [[nodiscard]] std::span<const assembly_opcode> assembly_opcodes(instruction_set target);
    [[nodiscard]] const assembly_opcode* find_instruction_name(instruction_set target, std::string_view name);
    [[nodiscard]] const assembly_opcode* find_opcode(instruction_set target, std::string_view mnemonic);
    [[nodiscard]] std::string_view instruction_predicates(instruction_set target, std::string_view record);
    [[nodiscard]] std::optional<instruction_set> instruction_namespace(std::string_view name);
    [[nodiscard]] std::string_view assembly_namespace(instruction_set target);
    [[nodiscard]] bool branch_operand(const assembly_opcode& op, std::size_t index);
    [[nodiscard]] bool arm_label_operand(std::string_view mnemonic);
    [[nodiscard]] bool names_local_label(instruction_set target, std::string_view destination);
    [[nodiscard]] bool returns_to_caller(const assembly_expression& code);
    // A terminating sequence occupying the whole body owns the return.
    [[nodiscard]] const assembly_expression* instruction_body(const compilation_context& context, symbol_id function);
    void check_instruction_safety(compilation_context& context);
    [[nodiscard]] bool native_instruction_signature(const compilation_context& context, symbol_id function);

    [[nodiscard]] constexpr bool native_instructions(instruction_set target) {
        return target == instruction_set::aarch64 || target == instruction_set::x86_64;
    }
} // namespace mamba
