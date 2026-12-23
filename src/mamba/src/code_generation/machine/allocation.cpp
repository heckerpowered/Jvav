#include <code_analysis/compilation.h>
#include <code_generation/machine/program.h>
#include <messages.h>

#include <algorithm>
#include <bitset>
#include <set>
#include <stdexcept>

namespace mamba::machine {
    frame_limit::frame_limit(const language_pack& language) : std::invalid_argument(language(msg::machine_slots)) {}

    namespace {
        using reg = std::size_t;

        class allocator {
            program& code;
            const target& machine;
            const register_file& registers;
            const language_pack& language;
            encoder output;
            std::vector<std::optional<value_id>> owners;
            static constexpr unsigned frame_slots = 256;
            unsigned first_spill;
            unsigned slots_used;
            std::bitset<frame_slots> spills;
            struct fixup {
                label target;
                std::size_t offset, size;
                std::optional<unsigned> condition;
            };
            std::vector<fixup> fixups;
            std::vector<std::optional<std::size_t>> offsets;

            unsigned encoding(reg index) const { return registers.locations[index].encoding; }

            const encoded_hook& storage(reg index, const std::string& role) const {
                return registers.banks.at(registers.locations[index].bits).hooks.at(role);
            }

            unsigned spill_slot(unsigned bits) {
                const auto count = registers.slot_count(bits);
                unsigned available = 0;
                for (unsigned slot = first_spill; slot < frame_slots; ++slot) {
                    available = spills[slot] ? 0 : available + 1;
                    if (available != count) continue;
                    const auto start = slot + 1 - count;
                    for (auto i = start; i <= slot; ++i) spills.set(i);
                    slots_used = std::max(slots_used, slot + 1);
                    return start;
                }
                throw frame_limit(language);
            }

            void prepare_write(reg index) {
                for (const auto other : registers.locations[index].conflicts) {
                    if (!owners[other]) continue;
                    auto& value = code.values[*owners[other]];
                    if (value.uses && !value.slot && !value.literal) {
                        value.slot = spill_slot(value.bits);
                        output.emit(storage(other, "store"), { *value.slot, encoding(other) });
                    }
                    owners[other].reset();
                }
            }

            unsigned eviction_cost(reg index) const {
                unsigned cost = 0;
                for (const auto other : registers.locations[index].conflicts) {
                    if (!owners[other]) continue;
                    const auto& value = code.values[*owners[other]];
                    if (value.uses) cost += value.slot || value.literal ? 1 : 2;
                }
                return cost;
            }

            reg choose(std::span<const reg> candidates) const {
                return *std::ranges::min_element(candidates, {}, [&](reg index) { return eviction_cost(index); });
            }

            void load(value_id id, reg index) {
                if (owners[index] == id) return;
                prepare_write(index);
                const auto source = std::ranges::find(owners, id);
                const auto& value = code.values[id];
                if (source != owners.end()) output.emit(storage(index, "copy"), { encoding(index), encoding(source - owners.begin()) });
                else if (value.literal) output.emit(storage(index, "materialize"), { encoding(index), *value.literal });
                else output.emit(storage(index, "load"), { encoding(index), value.slot.value() });
                owners[index] = id;
            }

            reg read(value_id id) {
                const auto source = std::ranges::find(owners, id);
                if (source != owners.end()) return source - owners.begin();
                const auto& bank = registers.banks.at(code.values[id].bits);
                const auto index = choose(registers.choices.at(bank.group));
                load(id, index);
                return index;
            }

            void consume(value_id id) {
                auto& value = code.values[id];
                if (--value.uses || !value.slot || *value.slot < first_spill) return;
                const auto end = *value.slot + registers.slot_count(value.bits);
                for (auto i = *value.slot; i < end; ++i) spills.reset(i);
            }

            struct input_request {
                value_id value;
                std::vector<reg> candidates;
                std::vector<std::size_t> positions;

                // If one occurrence accepts every register of the other, both
                // can use the narrower choice without losing a valid placement.
                bool share(value_id id, const std::vector<reg>& allowed, std::size_t position) {
                    if (value != id) return false;
                    if (candidates != allowed) {
                        const auto& tighter = candidates.size() < allowed.size() ? candidates : allowed;
                        const auto& wider = candidates.size() < allowed.size() ? allowed : candidates;
                        if (!std::ranges::all_of(tighter, [&](reg r) { return std::ranges::contains(wider, r); })) return false;
                        if (allowed.size() < candidates.size()) candidates = allowed;
                    }
                    positions.push_back(position);
                    return true;
                }
            };

            using placement = std::vector<std::optional<std::size_t>>;

            static void request_input(std::vector<input_request>& inputs, value_id id, const std::vector<reg>& allowed, std::size_t position) {
                for (auto& input : inputs) {
                    if (input.share(id, allowed, position)) return;
                }
                inputs.push_back({ id, allowed, { position } });
            }

            // Find simultaneous placements before moving any values. A later
            // fixed input may displace an earlier input with more choices.
            static bool assign(std::size_t input, const std::vector<input_request>& requests, placement& assignment, std::vector<bool>& visited) {
                for (const auto r : requests[input].candidates) {
                    if (visited[r] || assignment[r]) continue;
                    assignment[r] = input;
                    return true;
                }
                for (const auto r : requests[input].candidates) {
                    if (visited[r]) continue;
                    visited[r] = true;
                    if (!assign(*assignment[r], requests, assignment, visited)) continue;
                    assignment[r] = input;
                    return true;
                }
                return false;
            }

            bool place_inputs(std::vector<input_request>& inputs, placement& assignment) const {
                std::ranges::fill(assignment, std::nullopt);
                for (std::size_t i = 0; i < inputs.size(); ++i) {
                    std::vector<bool> visited(assignment.size());
                    if (assign(i, inputs, assignment, visited)) continue;

                    // The first i + 1 requests cannot all occupy distinct
                    // registers. A solution must share two uses of one value
                    // in the intersection of their register arrays.
                    for (std::size_t a = 0; a < i; ++a) {
                        for (std::size_t b = a + 1; b <= i; ++b) {
                            if (inputs[a].value != inputs[b].value) continue;
                            auto common = inputs[a].candidates;
                            std::erase_if(common, [&](reg r) { return !std::ranges::contains(inputs[b].candidates, r); });
                            if (common.empty()) continue;
                            auto merged = inputs;
                            merged[a].candidates = std::move(common);
                            auto& positions = merged[a].positions;
                            positions.insert(positions.end(), inputs[b].positions.begin(), inputs[b].positions.end());
                            merged.erase(merged.begin() + b);
                            if (!place_inputs(merged, assignment)) continue;
                            inputs = std::move(merged);
                            return true;
                        }
                    }
                    return false;
                }
                // A matching of distinct views can still assign two inputs
                // to the same storage. At least one of those choices must move.
                for (reg r = 0; r < assignment.size(); ++r) {
                    if (!assignment[r]) continue;
                    for (const auto alias : registers.locations[r].conflicts) {
                        if (alias >= r || !assignment[alias]) continue;
                        const auto original = assignment;
                        for (const auto blocked : { r, alias }) {
                            auto alternatives = inputs;
                            auto& allowed = alternatives[*original[blocked]].candidates;
                            if (allowed.size() == 1) continue;
                            std::erase(allowed, blocked);
                            if (!place_inputs(alternatives, assignment)) continue;
                            inputs = std::move(alternatives);
                            return true;
                        }
                        return false;
                    }
                }
                return true;
            }

            const std::vector<reg>& choices(const parameter& parameter, const selected_argument& arg) const {
                const auto found = registers.choices.find(parameter.machine_type);
                if (found == registers.choices.end() || found->second.empty()) {
                    throw std::invalid_argument(language(msg::machine_register_choices, parameter.machine_type));
                }
                const auto request = arg.register_request;
                if (request.empty() || request == parameter.machine_type) return found->second;
                const auto fixed = registers.choices.find(request);
                if (!registers.registers.contains(std::string(request)) || fixed == registers.choices.end() ||
                    !std::ranges::contains(found->second, fixed->second.front())) {
                    throw std::invalid_argument(language(msg::machine_register_choices, request));
                }
                return fixed->second;
            }

            struct constrained_operand {
                std::size_t position;
                std::vector<reg> allowed;
            };

            using registers_by_operand = std::vector<std::optional<reg>>;

            // Requests are ordered by the size of their register sets. Reject
            // an overfull set before trying permutations of the same registers.
            static bool has_capacity(const selected_instruction& instruction, const instruction_effects& effects, std::span<const constrained_operand> requests) {
                if (requests.empty() || requests.size() <= requests.front().allowed.size()) return true;
                std::set<reg> available;
                std::set<value_id> inputs;
                std::size_t temporaries = 0, early_outputs = 0, outputs = 0;
                for (const auto& request : requests) {
                    const auto i = request.position;
                    const auto& arg = instruction.arguments[i];
                    available.insert(request.allowed.begin(), request.allowed.end());
                    if (effects.directions[i] == access::temporary) ++temporaries;
                    if (arg.input) inputs.insert(*arg.input);
                    if (arg.output) ++outputs;
                    if (effects.early.contains(i) && !arg.input) ++early_outputs;
                    // A normal output may reuse an input after its last read.
                    const auto required = temporaries + std::max(inputs.size() + early_outputs, outputs);
                    if (required > available.size()) return false;
                }
                return true;
            }

            bool compatible(const selected_instruction& instruction, const instruction_effects& effects, const registers_by_operand& assigned, std::size_t position, reg candidate) const {
                const auto& arg = instruction.arguments[position];
                const auto& conflicts = registers.locations[candidate].conflicts;
                for (std::size_t i = 0; i < assigned.size(); ++i) {
                    if (!assigned[i] || !std::ranges::contains(conflicts, *assigned[i])) continue;
                    const auto& other = instruction.arguments[i];
                    if (effects.directions[position] == access::temporary || effects.directions[i] == access::temporary) return false;
                    if (arg.input && other.input && (arg.input != other.input || candidate != *assigned[i])) return false;
                    if (arg.output && other.output) return false;
                    if ((effects.early.contains(position) && other.input) || (effects.early.contains(i) && arg.input)) return false;
                }
                for (const auto& rule : effects.constraints) {
                    if (rule.first != position && rule.second != position) continue;
                    const bool first = rule.first == position;
                    const auto partner = assigned[first ? rule.second : rule.first];
                    if (first && encoding(candidate) % rule.alignment) return false;
                    if (!partner) continue;
                    if (std::ranges::contains(conflicts, *partner)) return false;
                    if (rule.kind == constraint_kind::distinct) continue;
                    const auto low = encoding(first ? candidate : *partner);
                    const auto high = encoding(first ? *partner : candidate);
                    if (!high || high - 1 != low) return false;
                }
                return true;
            }

            bool place_operands(const selected_instruction& instruction, const instruction_effects& effects, std::span<const constrained_operand> remaining, registers_by_operand& assigned) const {
                if (remaining.empty()) return true;
                const auto& next = remaining.front();
                for (const auto index : next.allowed) {
                    if (!compatible(instruction, effects, assigned, next.position, index)) continue;
                    assigned[next.position] = index;
                    if (place_operands(instruction, effects, remaining.subspan(1), assigned)) return true;
                    assigned[next.position].reset();
                }
                return false;
            }

            // Jointly place the reads, early writes and temporaries before
            // changing any register. A tied input stays in its output register.
            void execute_constrained(const selected_instruction& instruction, const instruction_effects& effects, lane_effects* lane) {
                const auto& parameters = code.context.function_syntax(instruction.function).parameters;
                const auto& args = instruction.arguments;
                std::vector<constrained_operand> requests;
                std::vector<std::uint64_t> encodings(args.size());
                for (std::size_t i = 0; i < args.size(); ++i) {
                    const auto& arg = args[i];
                    const auto scratch = effects.directions[i] == access::temporary;
                    if (!scratch && !arg.input && !arg.output) {
                        encodings[i] = arg.immediate;
                        continue;
                    }
                    const auto& allowed = scratch ? registers.temporary_choices.at(parameters[i].machine_type) : choices(parameters[i], arg);
                    auto& request = requests.emplace_back(i, allowed);
                    std::ranges::stable_sort(request.allowed, {}, [&](reg r) {
                        return arg.input && owners[r] == arg.input ? 0u : 1 + eviction_cost(r);
                    });
                }
                std::ranges::stable_sort(requests, {}, [](const auto& request) { return request.allowed.size(); });
                registers_by_operand assigned(args.size());
                if (!has_capacity(instruction, effects, requests) || !place_operands(instruction, effects, requests, assigned)) {
                    throw std::invalid_argument(language(msg::machine_register_choices, code.context[instruction.function].name));
                }
                for (const auto& request : requests) {
                    const auto i = request.position;
                    const auto r = *assigned[i];
                    if (args[i].input) load(*args[i].input, r);
                    encodings[i] = encoding(r);
                }
                for (const auto& arg : args) {
                    if (arg.input) consume(*arg.input);
                }
                for (std::size_t i = 0; i < args.size(); ++i) {
                    if (args[i].output || effects.directions[i] == access::temporary) prepare_write(*assigned[i]);
                }
                output.emit(instruction.function, instruction.role, encodings, 0, lane);
                for (std::size_t i = 0; i < args.size(); ++i) {
                    if (args[i].output) owners[*assigned[i]] = args[i].output;
                }
            }

            void execute(const selected_instruction& instruction, lane_effects* lane) {
                const auto id = instruction.function;
                if (const auto found = machine.effects.find({ id.file_index, id.index }); found != machine.effects.end()) {
                    const auto& effects = found->second;
                    if (instruction.direct || !effects.early.empty() || !effects.constraints.empty() || std::ranges::contains(effects.directions, access::temporary)) {
                        return execute_constrained(instruction, effects, lane);
                    }
                }
                const auto& parameters = code.context.function_syntax(instruction.function).parameters;
                const auto& args = instruction.arguments;
                std::vector<std::uint64_t> encodings(args.size());
                std::vector<input_request> inputs;
                std::optional<std::size_t> output_position;
                for (std::size_t i = 0; i < args.size(); ++i) {
                    const auto& arg = args[i];
                    if (arg.output) output_position = i;
                    if (!arg.input) {
                        encodings[i] = arg.immediate;
                        continue;
                    }
                    request_input(inputs, *arg.input, choices(parameters[i], arg), i);
                }

                for (auto& request : inputs) {
                    auto cost = [&](reg index) { return owners[index] == request.value ? 0u : 1 + eviction_cost(index); };
                    std::ranges::stable_sort(request.candidates, {}, cost);
                }
                placement assignment(owners.size());
                if (!place_inputs(inputs, assignment)) {
                    throw std::invalid_argument(language(msg::machine_register_choices, code.context[instruction.function].name));
                }

                std::optional<reg> destination;
                for (reg r = 0; r < assignment.size(); ++r) {
                    if (!assignment[r]) continue;
                    const auto& request = inputs[*assignment[r]];
                    load(request.value, r);
                    for (const auto position : request.positions) {
                        encodings[position] = encoding(r);
                        if (position == output_position) destination = r;
                    }
                }
                // All reads precede the write. An out operand can reuse any
                // dead input, while an inout operand must keep its location.
                for (const auto& arg : args) {
                    if (arg.input) consume(*arg.input);
                }
                if (output_position) {
                    const auto i = *output_position;
                    const auto& allowed = choices(parameters[i], args[i]);
                    if (!destination) destination = choose(allowed);
                    else if (eviction_cost(*destination) >= 2) {
                        for (const auto alternative : allowed) {
                            const auto& conflicts = registers.locations[alternative].conflicts;
                            if (std::ranges::any_of(conflicts, [&](reg r) { return assignment[r].has_value(); })) continue;
                            if (eviction_cost(alternative)) continue;
                            prepare_write(alternative);
                            output.emit(storage(alternative, "copy"), { encoding(alternative), encoding(*destination) });
                            destination = alternative;
                            break;
                        }
                    }
                    prepare_write(*destination);
                    encodings[i] = encoding(*destination);
                }
                output.emit(instruction.function, instruction.role, encodings, 0, lane);
                if (destination) owners[*destination] = args[*output_position].output;
            }

            void spill_registers() {
                for (reg i = 0; i < owners.size(); ++i) {
                    if (owners[i]) prepare_write(i);
                }
            }

            void write_slot(value_id id, unsigned slot) {
                const auto source = read(id);
                output.emit(storage(source, "store"), { slot, encoding(source) });
            }

            void execute(const store_slot& store) {
                // Parallel assignments at a block boundary may swap two
                // variables. Keep the old contents until their last use.
                if (store.replaced && *store.replaced != store.source) {
                    auto& old = code.values[*store.replaced];
                    if (old.uses && old.slot == store.slot) {
                        const auto saved = spill_slot(old.bits);
                        write_slot(*store.replaced, saved);
                        old.slot = saved;
                    }
                }
                if (code.values[store.source].slot != store.slot) write_slot(store.source, store.slot);
                consume(store.source);
            }

            void execute(const indexed_load& item) {
                const auto index = read(item.index);
                consume(item.index);
                const auto bits = code.values[item.result].bits;
                const auto& bank = registers.banks.at(bits);
                const auto destination = choose(registers.choices.at(bank.group));
                prepare_write(destination);
                output.member("load_element", { encoding(destination), encoding(index), item.array.first_slot, item.array.length, bits });
                owners[destination] = item.result;
            }

            const std::vector<reg>& bank_choices(value_id id) const {
                return registers.choices.at(registers.banks.at(code.values[id].bits).group);
            }

            void execute(const register_action& action) {
                std::vector<input_request> requests;
                std::vector<std::uint64_t> arguments(action.inputs.size() + action.result.has_value());
                if (action.result) request_input(requests, *action.result, bank_choices(*action.result), 0);
                for (std::size_t i = 0; i < action.inputs.size(); ++i) {
                    const auto id = action.inputs[i];
                    request_input(requests, id, bank_choices(id), i + action.result.has_value());
                }
                placement assignment(owners.size());
                if (!place_inputs(requests, assignment)) throw std::invalid_argument(language(msg::machine_register_choices, action.member));
                std::optional<reg> destination;
                for (reg r = 0; r < assignment.size(); ++r) {
                    if (!assignment[r]) continue;
                    const auto& request = requests[*assignment[r]];
                    if (request.value == action.result) destination = r;
                    else load(request.value, r);
                    for (const auto i : request.positions) arguments[i] = encoding(r);
                }
                for (const auto id : action.inputs) consume(id);
                if (destination) prepare_write(*destination);
                arguments.insert(arguments.end(), action.immediates.begin(), action.immediates.end());
                output.member(action.member, arguments);
                if (destination) owners[*destination] = action.result;
            }

            void emit_relocated(std::string_view member, const std::string& symbol, unsigned type, bool relative, std::initializer_list<std::uint64_t> arguments) {
                if (!std::in_range<unsigned>(output.position())) throw std::invalid_argument(language(msg::machine_branch_size));
                const auto start = static_cast<unsigned>(output.position());
                code.frame->relocations.push_back({ start, symbol, type, relative });
                output.member(member, arguments);
                if (output.position() - start != 4) throw std::invalid_argument(language(msg::machine_hook, member));
            }

            void execute(const symbol_address& address) {
                const auto destination = choose(bank_choices(address.result));
                prepare_write(destination);
                const auto page = address.external ? "external_page_relocation" : "page_relocation";
                const auto offset = address.external ? "external_offset_relocation" : "offset_relocation";
                const auto finish = address.external ? "external_address_offset" : "address_offset";
                emit_relocated("address_page", address.symbol, output.property(page), true, { encoding(destination) });
                emit_relocated(finish, address.symbol, output.property(offset), false, { encoding(destination) });
                owners[destination] = address.result;
            }

            void execute(thread_fence fence) {
                if (const auto order = code.values[fence.order].literal) {
                    if (*order != static_cast<unsigned>(fence_order::relaxed)) output.member("fence", { *order });
                } else {
                    output.member("dynamic_fence", { encoding(read(fence.order)) });
                }
                consume(fence.order);
            }

            void execute(const native_sequence& sequence) {
                // Physical registers belong to the whole sequence. Inserting a
                // spill between instructions would also invalidate label offsets.
                spill_registers();
                output.append(sequence.bytes);
                // The native ABI keeps the slot base in a volatile register.
                if (code.frame) output.member("resume_frame", { code.frame->outgoing_bytes });
            }

            void execute(label target) {
                spill_registers();
                offsets.at(target.index) = output.position();
            }

            static void emit_branch(encoder& destination, std::optional<unsigned> condition, std::uint32_t distance) {
                if (condition) destination.member("jump_if_zero", { *condition, distance });
                else destination.member("jump", { distance });
            }

            void execute(const branch& jump) {
                std::optional<unsigned> condition;
                if (jump.if_zero) {
                    condition = encoding(read(*jump.if_zero));
                    consume(*jump.if_zero);
                }
                spill_registers();
                const auto start = output.position();
                emit_branch(output, condition, 0);
                fixups.push_back({ jump.target, start, output.position() - start, condition });
            }

            void resolve_labels() {
                for (const auto& item : fixups) {
                    const auto target = offsets.at(item.target.index).value();
                    const auto distance = static_cast<std::int64_t>(target) - static_cast<std::int64_t>(item.offset);
                    if (!std::in_range<std::int32_t>(distance)) throw std::invalid_argument(language(msg::machine_branch_size));
                    encoder resolved(code, machine, language);
                    emit_branch(resolved, item.condition, static_cast<std::uint32_t>(distance));
                    output.patch(item.offset, item.size, resolved.take());
                }
            }

            unsigned stage_argument(value_id id) {
                auto& value = code.values[id];
                if (value.slot) return *value.slot;
                const auto slot = spill_slot(value.bits);
                write_slot(id, slot);
                value.slot = slot;
                return slot;
            }

            void execute(const system_call& call) {
                spill_registers();
                std::array<unsigned, 7> slots;
                for (std::size_t i = 0; i < call.arguments.size(); ++i) slots[i] = stage_argument(call.arguments[i]);
                spill_registers();
                if (call.arguments.size() == 7)
                    output.member("syscall6", { slots[0], slots[1], slots[2], slots[3], slots[4], slots[5], slots[6] });
                else output.member("syscall3", { slots[0], slots[1], slots[2], slots[3] });
                output.member("resume_frame", { code.frame->outgoing_bytes });
                for (const auto id : call.arguments) consume(id);
                auto& result = code.values[call.result];
                if (!result.uses) return;
                result.slot = spill_slot(result.bits);
                output.member("call_result", { *result.slot, result.bits, 0 });
            }

            void execute(const native_call& call) {
                auto& frame = *code.frame;
                // A call can overwrite every caller-saved register. Stage all
                // arguments before loading the first argument register.
                spill_registers();
                const auto* address = std::get_if<value_id>(&call.target);
                if (address) stage_argument(*address);
                for (const auto& [id, location] : call.arguments) stage_argument(id);
                spill_registers();
                for (const auto& [id, location] : call.arguments) {
                    output.member("pass_argument", { *code.values[id].slot, location.position, location.bits, location.stack_offset, location.floating });
                    consume(id);
                }
                if (address) {
                    output.member("invoke_indirect", { *code.values[*address].slot });
                    consume(*address);
                } else {
                    emit_relocated("invoke", std::get<std::string>(call.target), frame.call_relocation, true, {});
                }
                output.member("resume_frame", { frame.outgoing_bytes });
                for (std::size_t i = 0; i < call.results.size(); ++i) {
                    auto& result = code.values[call.results[i]];
                    if (!result.uses) continue;
                    result.slot = spill_slot(result.bits);
                    if (call.results.size() == 1) output.member("call_result", { *result.slot, result.bits, call.floating });
                    else output.member("receive_parameter", { *result.slot, i, result.bits, 0, 0 });
                }
            }

            void emit_operations(std::span<const selected_step> operations) {
                std::set<std::string_view> previous;
                lane_effects direct;
                for (const auto& step : operations) {
                    if (const auto* action = std::get_if<control>(&step)) {
                        direct.outputs.clear();
                        std::visit([&](const auto& item) { execute(item); }, *action);
                        continue;
                    }
                    const auto& op = std::get<selected_operation>(step);
                    // Consecutive direct instructions can pass implicit state
                    // such as condition flags. A control edge ends that sequence.
                    if (op.instructions.size() == 1 && op.instructions.front().direct) {
                        execute(op.instructions.front(), &direct);
                        continue;
                    }
                    direct.outputs.clear();
                    lane_effects lane;
                    for (const auto& instruction : op.instructions) execute(instruction, &lane);
                    if (!op.carry_chain) continue;
                    // Only the branch taken during expansion determines which
                    // carry registers the next lane can read and update.
                    if (consumes_carry(op.hook)) {
                        const bool propagates = !lane.inputs.empty() && std::ranges::includes(previous, lane.inputs) && std::ranges::includes(lane.outputs, lane.inputs);
                        if (!propagates) throw std::invalid_argument(language(msg::machine_carry, op.hook));
                    }
                    previous = std::move(lane.outputs);
                }
            }

            std::string finish_frame() {
                auto& frame = *code.frame;
                encoder entry(code, machine, language);
                entry.member("begin_frame", { slots_used, frame.outgoing_bytes });
                for (const auto& [slot, location] : frame.parameters) {
                    entry.member("receive_parameter", { slot, location.position, location.bits, location.stack_offset, location.floating });
                }
                for (auto& relocation : frame.relocations) {
                    if (!std::in_range<unsigned>(entry.position() + relocation.offset)) throw std::invalid_argument(language(msg::machine_branch_size));
                    relocation.offset += static_cast<unsigned>(entry.position());
                }
                auto slot = code.output_slot;
                for (std::size_t i = 0; i < code.output.size(); ++i) {
                    const auto bits = code.values[code.output[i]].bits;
                    if (code.output.size() == 1) output.member("return_value", { slot, bits, frame.floating });
                    else output.member("pass_argument", { slot, i, bits, 0, 0 });
                    slot += registers.slot_count(bits);
                }
                output.member("end_frame", {});
                return entry.take() + output.take();
            }

        public:
            allocator(program& code, const target& machine, const register_file& registers, const language_pack& language) :
                code(code), machine(machine), registers(registers), language(language), output(code, machine, language), owners(registers.locations.size()),
                first_spill(code.frame_slots), slots_used(first_spill), offsets(code.labels) {
                if (first_spill > frame_slots) throw frame_limit(language);
            }

            std::string run(std::span<const selected_step> operations) {
                emit_operations(operations);
                auto slot = code.output_slot;
                for (const auto id : code.output) {
                    if (code.values[id].slot != slot) write_slot(id, slot);
                    slot += registers.slot_count(code.values[id].bits);
                    consume(id);
                }
                resolve_labels();
                if (code.frame) return finish_frame();
                return output.finish();
            }
        };
    }

    std::string allocate(program& code, const target& machine, const register_file& registers, const language_pack& language) {
        const auto instructions = select_instructions(code, machine, language);
        return allocator(code, machine, registers, language).run(instructions);
    }
}
