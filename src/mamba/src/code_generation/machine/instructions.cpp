#include <code_generation/machine/instructions.h>
#include <code_generation/source_error.h>
#include <code_analysis/assembly.h>
#include <code_analysis/compilation.h>
#include <messages.h>

#include <charconv>
#include <stdexcept>

namespace mamba::machine {
    namespace {
        using label_map = std::map<std::string_view, std::size_t, std::less<>>;

        std::optional<std::uint64_t> unsigned_value(std::string_view text) {
            if (text.empty()) return {};
            std::uint64_t value{};
            const auto end = text.data() + text.size();
            const auto parsed = std::from_chars(text.data(), end, value);
            if (parsed.ec != std::errc{} || parsed.ptr != end) return {};
            return value;
        }

        std::optional<unsigned> condition(std::string_view name) {
            static constexpr std::string_view codes[] = {
                "eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "al", "nv"
            };
            if (name == "cs") name = "hs";
            if (name == "cc") name = "lo";
            const auto found = std::ranges::find(codes, name);
            if (found == std::end(codes)) return {};
            return static_cast<unsigned>(found - codes);
        }

        std::optional<unsigned> barrier_domain(std::string_view name) {
            static constexpr std::string_view domains[] = {
                "", "oshld", "oshst", "osh", "", "nshld", "nshst", "nsh", "", "ishld", "ishst", "ish", "", "ld", "st", "sy"
            };
            const auto found = std::ranges::find(domains, name);
            if (name.empty() || found == std::end(domains)) return {};
            return static_cast<unsigned>(found - domains);
        }

        struct invocation {
            std::string_view name;
            std::vector<std::string> operands;
        };

        // Jvav instruction declarations provide all encodings. This conversion
        // handles target syntax such as a symbolic distance or a byte address.
        invocation operands_for(const assembly_instruction& instruction, const label_map& labels, std::size_t position, const language_pack& language) {
            invocation result{ instruction.mnemonic, instruction.operands };
            auto& [name, args] = result;
            if (name == "b" || name.starts_with("b.") || name == "cbz" || name == "cbnz") {
                if (args.empty()) throw std::invalid_argument(language(msg::instruction_label));
                const auto target = labels.find(args.back());
                if (target == labels.end()) throw std::invalid_argument(language(msg::instruction_label));
                const auto range = std::int64_t{ 1 } << (name == "b" ? 25 : 18);
                const auto distance = static_cast<std::int64_t>(target->second) - static_cast<std::int64_t>(position);
                if (distance < -range || distance >= range) throw std::invalid_argument(language(msg::machine_immediate, args.back()));
                args.back() = std::to_string(distance & (range * 2 - 1));
                if (name.starts_with("b.")) {
                    const auto code = condition(name.substr(2));
                    if (!code) throw std::invalid_argument(language(msg::instruction_unsupported, name));
                    args.insert(args.begin(), std::to_string(*code));
                    name = "b_cond";
                }
            } else if ((name == "csel" || name == "cset") && !args.empty()) {
                if (const auto code = condition(args.back())) args.back() = std::to_string(*code);
            } else if (name == "dmb" || name == "dsb") {
                if (args.empty()) args.push_back("sy");
                if (const auto domain = barrier_domain(args.back())) args.back() = std::to_string(*domain);
            } else if (name == "isb" && args.size() == 1 && args.front() == "sy") {
                args.clear();
            } else if (name == "mov" && args.size() == 2 && unsigned_value(args[1])) {
                name = "movz";
            } else if (name == "mov" && args.size() == 2 && std::ranges::any_of(args, [](const auto& arg) { return arg == "sp" || arg == "wsp"; })) {
                name = "add";
                args.push_back("0");
            } else if ((name == "add" || name == "movk") && !args.empty() && args.back().starts_with("lsl(") && args.back().ends_with(')')) {
                const auto shift = unsigned_value(std::string_view(args.back()).substr(4, args.back().size() - 5));
                if (!shift || (name == "movk" && *shift % 16)) throw std::invalid_argument(language(msg::machine_immediate, args.back()));
                args.back() = std::to_string(name == "movk" ? *shift / 16 : *shift);
            } else if (name == "ldr" || name == "str" || name == "ldp" || name == "stp" || name == "ldxr" || name == "stxr" || name == "casp") {
                const auto count = name == "casp" ? 5u : name == "ldp" || name == "stp" || name == "stxr" ? 3u : 2u;
                if (args.size() != count || !args.back().starts_with('[') || !args.back().ends_with(']'))
                    throw std::invalid_argument(language(msg::instruction_unsupported, name));
                auto address = args.back().substr(1, args.back().size() - 2);
                const auto comma = address.find(',');
                args.back() = address.substr(0, comma);
                if (name == "ldr" || name == "str") args.push_back(comma == address.npos ? "0" : address.substr(comma + 1));
                else if (comma != address.npos) throw std::invalid_argument(language(msg::instruction_unsupported, name));
            }
            for (auto& arg : args) {
                if (arg == "fp") arg = "x29";
                if (arg == "lr") arg = "x30";
            }
            return result;
        }

        bool compatible(const instruction_effects& effects, std::span<const register_storage* const> arguments) {
            for (const auto& rule : effects.constraints) {
                const auto* first = arguments[rule.first];
                const auto* second = arguments[rule.second];
                if (!first || !second || first->overlaps(*second)) return false;
                if (*first->encoding % rule.alignment) return false;
                if (rule.kind == constraint_kind::consecutive && *second->encoding != *first->encoding + 1) return false;
            }
            for (std::size_t i = 0; i < arguments.size(); ++i) {
                if (!arguments[i] || effects.directions[i] == access::input) continue;
                for (std::size_t j = 0; j < arguments.size(); ++j) {
                    if (i == j || !arguments[j]) continue;
                    if (effects.directions[j] == access::input && !effects.early.contains(i)) continue;
                    if (arguments[i]->writes_into(*arguments[j])) return false;
                }
            }
            return true;
        }

        struct encoding {
            symbol_id function;
            std::vector<std::uint64_t> arguments;
        };

        std::optional<encoding> match(const compilation_context& context, const target& machine, symbol_id id, const invocation& call) {
            const auto& fn = context.function_syntax(id);
            if (!fn.is_instruction || fn.parameters.size() != call.operands.size()) return {};
            const auto& registers = std::get<register_file>(machine.storage);
            const auto& effects = machine.effects.at({ id.file_index, id.index });
            std::vector<const register_storage*> views(fn.parameters.size());
            encoding result{ id };
            for (std::size_t i = 0; i < fn.parameters.size(); ++i) {
                const auto& type = fn.parameters[i].machine_type;
                const auto& operand = call.operands[i];
                if (fn.parameters[i].temporary || type == "stack_slot") return {};
                if (const auto bits = width(type)) {
                    const auto number = unsigned_value(operand);
                    if (!number || (bits < 64 && (*number >> bits))) return {};
                    result.arguments.push_back(*number);
                    continue;
                }
                const auto reg = registers.registers.find(operand);
                if (reg == registers.registers.end() || !reg->second.encoding) return {};
                const auto group = registers.members.find(type);
                if (operand != type && (group == registers.members.end() || !group->second.contains(operand))) return {};
                views[i] = &reg->second;
                result.arguments.push_back(*reg->second.encoding);
            }
            if (!compatible(effects, views)) return {};
            return result;
        }

        encoding resolve(const program& code, const target& machine, const invocation& call, const language_pack& language) {
            std::optional<encoding> selected;
            for (const auto id : lookup(code.context, machine.architecture, call.name)) {
                auto candidate = match(code.context, machine, id, call);
                if (!candidate) continue;
                if (selected) throw std::invalid_argument(language(msg::machine_ambiguous, call.name));
                selected = std::move(candidate);
            }
            if (!selected) throw std::invalid_argument(language(msg::instruction_unsupported, call.name));
            return std::move(*selected);
        }

        void check_target(const program& code, const target& machine, std::size_t file, const assembly_expression& sequence) {
            std::string_view owner = machine.architecture;
            while (!owner.empty() && owner != "aarch64") owner = code.context.machine_functions.at(std::string(owner)).base;
            if (!owner.empty() && sequence.target == instruction_set::aarch64 && std::holds_alternative<register_file>(machine.storage)) return;
            const auto& language = code.context.files[file].syntax.language;
            throw source_error(file, sequence.instructions.front().span, language(msg::llvm_assembly_target, machine.architecture));
        }
    } // namespace

    std::string encode_body(const program& code, const target& machine, symbol_id function, const assembly_expression& body) {
        const auto file = function.file_index;
        const auto& context = code.context;
        const auto& language = context.files[file].syntax.language;
        check_target(code, machine, file, body);

        label_map labels;
        std::size_t position = 0;
        for (const auto& instruction : body.instructions) {
            if (instruction.mnemonic != "label") ++position;
            else if (!labels.emplace(instruction.operands.front(), position).second)
                throw source_error(file, instruction.span, language(msg::instruction_label));
        }
        encoder output(code, machine, language);
        lane_effects state;
        position = 0;
        for (const auto& instruction : body.instructions) {
            if (instruction.mnemonic == "label") continue;
            try {
                auto call = operands_for(instruction, labels, position++, language);
                const auto selected = resolve(code, machine, call, language);
                const auto start = output.position();
                output.emit(selected.function, call.name, selected.arguments, 0, &state);
                // Label offsets assume one architectural word per statement.
                if (output.position() != start + machine.program_bits / 8) throw std::invalid_argument(language(msg::machine_branch_size));
            } catch (const std::invalid_argument& error) {
                throw source_error(file, instruction.span, error.what());
            }
        }
        return output.take();
    }

    void append_instructions(program& code, const target& machine, std::size_t file, const assembly_expression& sequence) {
        check_target(code, machine, file, sequence);
        const auto& language = code.context.files[file].syntax.language;
        for (const auto& instruction : sequence.instructions) {
            const auto& name = instruction.mnemonic;
            if (name != "nop" && name != "yield" && name != "isb" && name != "dmb" && name != "dsb" &&
                name != "sev" && name != "sevl" && name != "wfe" && name != "wfi")
                throw source_error(file, instruction.span, language(msg::llvm_assembly_mixed, name));
            try {
                const auto selected = resolve(code, machine, operands_for(instruction, {}, 0, language), language);
                selected_instruction step{ selected.function, name, {}, true };
                for (const auto arg : selected.arguments) step.arguments.push_back({ {}, {}, arg });
                code.steps.emplace_back(std::move(step));
            } catch (const std::invalid_argument& error) {
                throw source_error(file, instruction.span, error.what());
            }
        }
    }
} // namespace mamba::machine
