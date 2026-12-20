#include <code_generation/machine/program.h>
#include <code_analysis/binding/evaluation.h>
#include <messages.h>

#include <random>
#include <stdexcept>
#include <utility>

namespace mamba::machine {
    std::int32_t choose_candidate(std::int32_t count) {
        // Targets that never request a choice do not seed or advance the engine.
        static thread_local std::mt19937 engine{ std::random_device{}() };
        return std::uniform_int_distribution<std::int32_t>(0, count - 1)(engine);
    }

    namespace {
        // Match the integer encodings used by std.intrinsic.aarch64. Check
        // after instruction selection, including prologues and branch fixups.
        bool checked_aarch64_word(unsigned word, std::string_view role) {
            if (role == "jump_if_zero") return (word >> 24) == 0x34; // CBZ Wn
            if (role == "jump") return (word >> 26) == 0x05;         // B
            if (role == "invoke") return word == 0x94000000;          // BL relocation
            if (role == "trap") return word == 0xd4200060;
            if (word == 0xd65f03c0) return role == "end_frame";
            if (word == 0xa9bf7bfd || word == 0xa8c17bfd) return true; // Save/restore FP and LR.
            if ((word & 0x3f000000) == 0x39000000) return true;      // Integer LDR/STR, unsigned offset.
            if ((word & 0x1f000000) == 0x11000000) return true;      // ADD/SUB immediate.
            if ((word & 0x1f000000) == 0x0b000000) return true;      // ADD/SUB register.
            if ((word & 0x1f000000) == 0x0a000000) return true;      // Logical register.
            if ((word & 0x1f800000) == 0x12800000) return true;      // Move wide.
            if ((word & 0x1f800000) == 0x13000000) return true;      // Bitfield.
            if ((word & 0x7fe00000) == 0x1a800000) return true;      // CSEL and CSET.
            return (word & 0x7fe0f000) == 0x1ac02000;               // Variable shifts.
        }

        symbol_id require_member(const compilation_context& context, const target& machine, const language_pack& language, std::string_view name, std::size_t count, type_symbol result) {
            const auto found = machine.members.find(name);
            if (found == machine.members.end()) throw std::invalid_argument(language(msg::machine_missing, name));
            const auto& function = std::get<function_symbol>(context[found->second].value);
            if (function.parameters.size() != count || function.return_type != result) throw std::invalid_argument(language(msg::machine_hook, name));
            for (const auto param : function.parameters) {
                const auto type = std::get<parameter_symbol>(context[param].value).type;
                if (type != integer_type(32, true)) throw std::invalid_argument(language(msg::machine_hook, name));
            }
            return found->second;
        }
    }

    unsigned encoder::property(std::string_view name, std::initializer_list<unsigned> arguments) const {
        const auto type = integer_type(32, true);
        const auto function = require_member(context, machine, language, name, arguments.size(), type);
        std::vector<constant_value> values;
        for (const auto arg : arguments) values.emplace_back(sized_integer{ type, std::to_string(arg) });
        auto reject_output = [&](auto...) { throw std::invalid_argument(language(msg::machine_hook, name)); };
        detail::machine_encoding stage{ reject_output, reject_output };
        const auto answer = detail::expand_machine(context, { machine, std::move(stage), cpu_features }, function, values);
        const auto* integer = std::get_if<sized_integer>(&answer);
        if (!integer) throw std::invalid_argument(language(msg::machine_hook, name));
        return static_cast<unsigned>(integer->low_bits());
    }

    void encoder::member(std::string_view name, std::span<const std::uint64_t> arguments) {
        const auto function = require_member(context, machine, language, name, arguments.size(), type_symbol::void_type);
        emit(function, name, arguments);
    }

    void encoder::patch(std::size_t offset, std::size_t size, std::string_view bytes) {
        if (size != bytes.size()) throw std::invalid_argument(language(msg::machine_branch_size));
        image.replace(offset, size, bytes);
    }

    const encoded_hook& encoder::lookup(std::string_view role) const {
        const auto hook = machine.hooks.find(role);
        if (hook == machine.hooks.end()) throw std::invalid_argument(language(msg::machine_missing, role));
        return hook->second;
    }

    void encoder::emit(const encoded_hook& hook, std::initializer_list<std::uint64_t> arguments, unsigned below) {
        emit(hook.function, context[hook.function].name, arguments, below);
    }

    void encoder::emit(symbol_id function, std::string_view role, std::span<const std::uint64_t> arguments, unsigned below, lane_effects* lane) {
        const auto& parameters = std::get<function_symbol>(context[function].value).parameters;
        if (arguments.size() != parameters.size()) throw std::logic_error("incorrect machine hook arity");
        std::vector<constant_value> values;
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            const auto type = std::get<parameter_symbol>(context[parameters[i]].value).type;
            values.emplace_back(sized_integer{ type, std::to_string(arguments[i]) });
        }
        const auto* layout = std::get_if<stack_layout>(&machine.storage);
        const auto* hook = layout ? &lookup(role) : nullptr;
        std::vector<unsigned> stack(hook ? hook->inputs : 0, 32);
        const auto start = image.size();
        auto emit_word = [&](unsigned width, unsigned value) {
            if (width != machine.program_bits) throw std::invalid_argument(language(msg::machine_encoding, role));
            if (constant_time && !checked_aarch64_word(value, role))
                throw std::invalid_argument(language(msg::constant_time_machine, role));
            for (unsigned shift = 0; shift < width; shift += 8) image.push_back(static_cast<char>(value >> shift));
        };
        auto apply_effects = [&](symbol_id id) {
            const auto& effects = machine.effects.at({ id.file_index, id.index });
            if (!layout) {
                if (is_storage_hook(role) && !effects.invalidates.empty()) throw std::invalid_argument(language(msg::machine_hook, role));
                const auto& state = std::get<register_file>(machine.storage).mutable_implicit;
                for (const auto& read : effects.reads) {
                    if (!state.contains(read.text) || role == "finish") continue;
                    if (lane && lane->outputs.contains(read.text)) continue;
                    if (!consumes_carry(role)) throw std::invalid_argument(language(msg::machine_hook, role));
                    if (lane && !lane->outputs.contains(read.text)) lane->inputs.insert(read.text);
                }
                if (lane) {
                    for (const auto& write : effects.invalidates) lane->outputs.insert(write.text);
                }
                return;
            }
            for (const auto& action : effects.stack) {
                const auto bits = width(action.type.text);
                if (action.push) {
                    if (below + stack.size() >= layout->depth) throw std::invalid_argument(language(msg::machine_stack_overflow, role));
                    stack.push_back(bits);
                } else {
                    if (stack.empty()) throw std::invalid_argument(language(msg::machine_stack_underflow, role));
                    if (stack.back() != bits) throw std::invalid_argument(language(msg::machine_stack_effect, role));
                    stack.pop_back();
                }
            }
        };
        // Branches are encoded twice. Their reserved space must not depend on a draw.
        const auto choose = role == "jump" || role == "jump_if_zero" ? nullptr : choose_candidate;
        detail::expand_machine(context, { machine, detail::machine_encoding{ emit_word, apply_effects }, cpu_features, choose }, function, values);
        if (hook && (stack.size() != hook->outputs || (hook->outputs && stack.back() != 32))) {
            throw std::invalid_argument(language(msg::machine_stack_effect, role));
        }
        if (start == image.size()) throw std::invalid_argument(language(msg::machine_encoding, role));
    }

    std::string encoder::finish() {
        emit(lookup("finish"), {});
        return std::move(image);
    }
}
