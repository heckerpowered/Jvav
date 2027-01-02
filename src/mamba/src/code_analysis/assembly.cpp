#include <library_roles.h>
#include <code_analysis/assembly.h>
#include <code_analysis/compilation.h>
#include <messages.h>

#include "binding/analysis_functions.h"

#include <algorithm>
#include <array>
#include <unordered_set>

namespace mamba {
    namespace {
        struct encoding_constraint {
            const char* record;
            const char* predicates;
        };

#include <opcodes.inc>

        constexpr auto namespaces = std::to_array(library_roles::instruction_namespaces);
    } // namespace

    std::span<const assembly_register> assembly_registers(instruction_set target) {
        if (target == instruction_set::aarch64) return aarch64_registers;
        if (target == instruction_set::x86_64) return x86_64_registers;
        return {};
    }

    const assembly_register* find_register(instruction_set target, std::string_view name) {
        const auto entries = assembly_registers(target);
        const auto pos = std::ranges::lower_bound(entries, name, {}, &assembly_register::name);
        return pos != entries.end() && pos->name == name ? &*pos : nullptr;
    }

    std::span<const assembly_opcode> assembly_opcodes(instruction_set target) {
        switch (target) {
            case instruction_set::aarch64: return aarch64_opcodes;
            case instruction_set::x86_64: return x86_64_opcodes;
            case instruction_set::jvm: return jvm_opcodes;
            case instruction_set::msil: return msil_opcodes;
        }
        return {};
    }

    const assembly_opcode* find_instruction_name(instruction_set target, std::string_view name) {
        const auto entries = assembly_opcodes(target);
        const auto pos = std::ranges::lower_bound(entries, name, {}, &assembly_opcode::name);
        return pos != entries.end() && pos->name == name ? &*pos : nullptr;
    }

    const assembly_opcode* find_opcode(instruction_set target, std::string_view mnemonic) {
        if (mnemonic == "label") return nullptr;
        if (const auto* op = find_instruction_name(target, mnemonic); op && op->mnemonic == mnemonic) return op;
        std::string name(mnemonic);
        if (mnemonic == "return" || mnemonic == "break" || mnemonic == "throw") name += '_';
        std::ranges::replace(name, '.', '_');
        const auto* op = find_instruction_name(target, name);
        return op && op->mnemonic == mnemonic ? op : nullptr;
    }

    std::size_t register_operand_count(instruction_set target, std::string_view mnemonic) {
        if (!native_instructions(target)) return 0;
        if (mnemonic == "mov") return 2;
        const bool arm = target == instruction_set::aarch64;
        if (arm ? mnemonic == "fsqrt" : mnemonic == "sqrtsd" || mnemonic == "sqrtss") return 2;
        if (mnemonic == "add" || mnemonic == "sub" || mnemonic == "and" ||
            (arm ? mnemonic == "orr" || mnemonic == "eor" : mnemonic == "or" || mnemonic == "xor"))
            return arm ? 3 : 2;
        return 0;
    }

    unsigned register_operand_width(const symbol& value, std::string_view mnemonic) {
        if (value.scalar) return 0;
        type_symbol type;
        if (const auto* param = std::get_if<parameter_symbol>(&value.value)) {
            if (param->borrow != borrow_kind::none || param->requires_constant) return 0;
            type = param->type;
        } else if (const auto* var = std::get_if<variable_symbol>(&value.value)) {
            type = var->type.value_or(type_symbol::error);
        } else return 0;
        if (mnemonic == "fsqrt" || mnemonic == "sqrtsd" || mnemonic == "sqrtss") {
            if (type == type_symbol::real && mnemonic != "sqrtss") return 64;
            if (type == type_symbol::single && mnemonic != "sqrtsd") return 32;
            return 0;
        }
        if (!is_integer(type) || is_character(type)) return 0;
        const auto bits = integer_width(type);
        return bits == 32 || bits == 64 ? bits : 0;
    }

    std::optional<instruction_slot> referenced_slot(instruction_set target, const assembly_instruction& instruction) {
        using enum instruction_storage;
        if (native_instructions(target)) return {};
        std::string_view name = instruction.mnemonic;
        auto operands = std::span(instruction.operands);
        if (name == "wide" && !operands.empty()) {
            name = operands.front();
            operands = operands.subspan(1);
        }
        const auto slot = [&](instruction_storage storage, bool written) {
            std::string_view spelling = operands.empty() ? std::string_view{} : operands.front();
            if (spelling.find_first_of("0123456789+-") == 0) spelling = {};
            return instruction_slot{ storage, spelling, written };
        };
        if (target == instruction_set::jvm) {
            if (name == "getstatic" || name == "putstatic") return slot(global, name == "putstatic");
            const auto* op = find_opcode(target, name);
            if (!op) return {};
            if (op->kind == "LOAD") return slot(jvm_slot, false);
            if (op->kind == "STORE" || op->kind == "INCREMENT") return slot(jvm_slot, true);
            return {};
        }
        // Taking the address permits an indirect store in the same sequence.
        if (name.starts_with("ldarg") || name.starts_with("starg")) return slot(argument, !name.starts_with("ldarg") || name.starts_with("ldarga"));
        if (name.starts_with("ldloc") || name.starts_with("stloc")) return slot(local, !name.starts_with("ldloc") || name.starts_with("ldloca"));
        if (name == "ldsfld" || name == "ldsflda" || name == "stsfld") return slot(global, name != "ldsfld");
        return {};
    }

    const assembly_expression* instruction_body(const compilation_context& context, symbol_id function) {
        const auto* body = context.function_syntax(function).body();
        if (!body) return nullptr;
        const auto& tree = context.files[function.file_index].syntax.tree;
        const auto* block = std::get_if<block_statement>(&tree[*body].value);
        if (!block || block->statements.size() != 1) return nullptr;
        const auto* statement = std::get_if<expression_statement>(&tree[block->statements.front()].value);
        if (!statement) return nullptr;
        const auto* code = std::get_if<assembly_expression>(&tree[statement->expression].value);
        return code && code->terminates ? code : nullptr;
    }

    namespace {
        bool privileged(instruction_set target, const assembly_instruction& op) {
            const std::string_view name = op.mnemonic;
            if (target == instruction_set::aarch64) {
                if (name == "mrs" || name == "msr") {
                    return std::ranges::any_of(op.operands, [](std::string_view reg) {
                        return reg.ends_with("_el1") || reg.ends_with("_el2") || reg.ends_with("_el3");
                    });
                }
                return name.starts_with("eret") || name == "hvc" || name == "smc" || name == "tlbi" || name == "at";
            }
            static constexpr std::string_view instructions[] = {
                "vmcall", "vmclear", "vmfunc", "vmlaunch", "vmptrld", "vmptrst", "vmread", "vmresume", "vmwrite",
                "vmxoff", "vmxon", "invept", "invvpid", "vmrun", "vmmcall", "vmload", "vmsave", "stgi", "clgi",
                "invlpga", "rdmsr", "wrmsr", "cli", "sti", "hlt", "lgdt", "lidt", "lldt", "ltr", "clts", "invd",
                "wbinvd", "invlpg", "invpcid", "swapgs", "xsetbv", "clac", "stac", "sysret", "sysretq", "sysexit"
            };
            if (std::ranges::contains(instructions, name)) return true;
            return name == "mov" && std::ranges::any_of(op.operands, [](std::string_view reg) {
                return (reg.starts_with("cr") || reg.starts_with("dr")) && reg.size() >= 3 && reg[2] >= '0' && reg[2] <= '9';
            });
        }
    }

    void detail::check_instruction(compilation_unit_result& file, const syntax_node& node, const std::unordered_set<const assembly_expression*>& unsafe_bodies) {
        const auto& code = std::get<assembly_expression>(node.value);
        if (!native_instructions(code.target) || code.bound_operands || node.unsafe_context || unsafe_bodies.contains(&code)) return;
        const auto op = std::ranges::find_if(code.instructions, [&](const auto& inst) { return privileged(code.target, inst); });
        const auto& language = file.syntax.language;
        if (op != code.instructions.end())
            file.binding_diagnostics.push_back({ op->span, language(msg::native_privilege, op->mnemonic) });
        else
            file.binding_diagnostics.push_back({ node.span, language(msg::native_unsafe) });
    }

    void check_instruction_safety(compilation_context& context) {
        std::unordered_set<const assembly_expression*> unsafe_bodies;
        for (const auto& [name, id] : context.functions) {
            if (context.files[id.file_index].syntax.tree.nodes.empty() || !context.function_syntax(id).unsafe_call) continue;
            if (const auto* code = instruction_body(context, id)) unsafe_bodies.insert(code);
        }
        for (auto& file : context.files)
            for (const auto& node : file.syntax.tree.nodes)
                if (std::holds_alternative<assembly_expression>(node.value)) detail::check_instruction(file, node, unsafe_bodies);
    }

    bool native_instruction_signature(const compilation_context& context, symbol_id function) {
        const auto scalar = [](type_symbol type) {
            if (is_integer(type)) return integer_width(type) <= 64;
            return is_enum_type(type) || is_pointer(type) ||
                   type == type_symbol::boolean || type == type_symbol::real;
        };
        const auto& signature = std::get<function_symbol>(context[function].value);
        if (signature.variadic || !signature.is_noexcept()) return false;
        if (signature.return_type != type_symbol::void_type && !scalar(signature.return_type)) return false;
        return std::ranges::all_of(signature.parameters, [&](symbol_id id) {
            const auto& param = std::get<parameter_symbol>(context[id].value);
            return param.borrow == borrow_kind::none && (param.requires_constant ? is_function_pointer(param.type) : scalar(param.type));
        });
    }

    bool branch_operand(const assembly_opcode& op, std::size_t index) {
        const auto name = op.mnemonic;
        if (op.target == instruction_set::aarch64) {
            if (name == "cbz" || name == "cbnz") return index == 1;
            if (name == "tbz" || name == "tbnz" || name.starts_with("cb")) return index == 2;
            return index == 0 && (name == "b" || name == "bl" || name.starts_with("b.") || name.starts_with("bc."));
        }
        if (op.target == instruction_set::x86_64)
            return index == 0 && (name.starts_with("j") || name.starts_with("loop") || name == "call" || name == "xbegin");
        if (name == "switch") return true;
        if (name == "tableswitch") return index != 1;
        if (name == "lookupswitch") return index % 2 == 0;
        return index == 0 && (op.kind == "BRANCH" || op.operand_type.ends_with("InlineBrTarget"));
    }

    bool arm_label_operand(std::string_view name) {
        if (name.starts_with("b.") || name.starts_with("bc.") || name.starts_with("cb")) return true;
        static constexpr std::string_view operations[] = {
            "b", "bl", "tbz", "tbnz", "adr", "adrp", "ldr", "ldrsw", "prfm",
            "autiasppc", "autibsppc", "retaasppc", "retabsppc"
        };
        return std::ranges::contains(operations, name);
    }

    bool names_local_label(instruction_set target, std::string_view destination) {
        if (!native_instructions(target)) return true;
        if (destination.empty() || (destination.front() >= '0' && destination.front() <= '9')) return false;
        if (destination.find_first_of("[]()+-*/") != destination.npos) return false;
        return target != instruction_set::x86_64 || !find_register(target, destination);
    }

    // A jump back to a local label and a return both end the Jvav block.
    // Only a return or a transfer out of the function can resume its caller.
    bool returns_to_caller(const assembly_expression& code) {
        return std::ranges::any_of(code.instructions, [&](const assembly_instruction& op) {
            const auto& name = op.mnemonic;
            switch (code.target) {
                case instruction_set::jvm: return name.ends_with("return");
                case instruction_set::msil: return name == "ret" || name == "jmp";
                case instruction_set::aarch64:
                    return name.starts_with("ret") || name == "br" || name.starts_with("braa") || name.starts_with("brab");
                case instruction_set::x86_64:
                    if (name.starts_with("ret") || name == "jmpabs") return true;
                    if (name != "jmp" || op.operands.empty()) return false;
                    // A bare branch name has already been resolved to a local
                    // label. An indirect jump can leave the function.
                    return !names_local_label(code.target, op.operands.front());
            }
            return false;
        });
    }

    std::string_view instruction_predicates(instruction_set target, std::string_view record) {
        std::span<const encoding_constraint> entries;
        if (target == instruction_set::x86_64) entries = x86_64_constraints;
        if (target == instruction_set::aarch64) entries = aarch64_constraints;
        auto key = [](const encoding_constraint& item) { return std::string_view(item.record); };
        const auto pos = std::ranges::lower_bound(entries, record, {}, key);
        if (pos == entries.end() || key(*pos) != record) return {};
        return pos->predicates;
    }

    std::optional<instruction_set> instruction_namespace(std::string_view name) {
        for (std::size_t i = 0; i < namespaces.size(); ++i)
            if (namespaces[i] == name) return static_cast<instruction_set>(i);
        return std::nullopt;
    }

    std::string_view assembly_namespace(instruction_set target) {
        return namespaces[static_cast<std::size_t>(target)];
    }
} // namespace mamba
