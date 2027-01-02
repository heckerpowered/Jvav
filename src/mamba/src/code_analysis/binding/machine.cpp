#include <code_analysis/compilation.h>
#include <library_roles.h>
#include <messages.h>

#include <algorithm>
#include <bit>
#include <set>
#include <utility>

namespace mamba::machine {
    constinit const std::string_view write_mode_type = library_roles::write_mode;
    constinit const std::string_view operation_type = library_roles::operation;

    namespace {
        struct invalid_declaration {};

        using write_error = binding_diagnostic::register_write;

        [[noreturn]] void reject(compilation_unit_result& file, const name& id, message_id<1> message, std::optional<write_error> write = {}) {
            file.binding_diagnostics.push_back({ id.span, file.syntax.language(message, id.text) });
            if (write) file.binding_diagnostics.back().detail = *write;
            throw invalid_declaration{};
        }

        write_mode resolve_mode(const declaration_index& declarations, compilation_unit_result& file, const write_argument& argument, bool low_slice = false) {
            const auto* value = file.expression_for(argument.expression);
            if (!value || value->type == type_symbol::error) throw invalid_declaration{};
            const auto span = file.syntax.tree[argument.expression].span;
            const write_error invalid{low_slice ? write_error::low_slice_mode : write_error::invalid_mode, argument.expression};
            if (!is_enum_type(value->type) || declarations.definition(value->type).name != write_mode_type) {
                reject(file, { declarations.spelling(value->type), span }, msg::machine_write_mode, invalid);
            }
            const auto* ordinal = std::get_if<std::int32_t>(&value->constant);
            if (!ordinal) throw invalid_declaration{}; // Constant evaluation already diagnosed the missing value.
            const auto& member = declarations.definition(value->type).members.at(*ordinal);
            if (member == "preserving") return write_mode::preserving;
            if (member == "zero_extending") return write_mode::zero_extending;
            if (member == "sign_extending") return write_mode::sign_extending;
            if (member == "undefined_upper") return write_mode::undefined_upper;
            reject(file, { member, span }, msg::machine_write_mode, invalid);
        }

        struct register_array {
            unsigned bits = 0;
            unsigned encoding_bits = 1;
            std::vector<register_storage> members;
            std::vector<std::size_t> declarations;
        };

        struct member {
            compilation_unit_result* file;
            const hook* syntax;
        };

        struct definition {
            compilation_unit_result& file;
            const architecture& syntax;
            bool bound = false;
            const definition* layout = nullptr;
            std::optional<architecture_kind> kind;
            std::map<std::string, member, std::less<>> members;
            std::vector<std::pair<compilation_unit_result*, const instruction*>> instructions;
            const definition* parent = nullptr;
            std::vector<definition*> derived;
        };

        bool binary(std::string_view key) {
            if (key == "shift_right_logical") return true;
            return std::ranges::any_of(binary_hooks, [key](const auto& hook) { return hook.integer == key || hook.floating == key; });
        }

        bool selection_signature(const hook& h) {
            const auto& key = h.id.text;
            const bool unary = key == "convert" || key == "to_floating";
            if (!binary(key) && !consumes_carry(key) && !unary && key != "select") return false;
            const auto count = unary ? 2u : key == "select" ? 4u : 3u;
            if (h.parameters.size() != count) return false;
            return std::ranges::all_of(h.parameters, [](const operand& p) { return p.type.text == "operand"; });
        }

        bool selection_contract(const hook& h) {
            return !h.code.function && selection_signature(h);
        }

        bool is_machine_operation(architecture_kind kind, std::string_view key) {
            if (binary(key) || key == "load" || key == "store" || key == "materialize" || key == "finish") return true;
            return kind == architecture_kind::registers && (key == "copy" || key == "convert" || key == "select" || key == "to_floating" || consumes_carry(key));
        }

        bool matches(const declaration_index& declarations, const member& inherited, const definition& arch, const hook& child) {
            const auto& parent = *inherited.syntax;
            const auto* layout = arch.layout ? &arch.layout->syntax : nullptr;
            auto same_type = [&](std::string_view expected, std::string_view actual) {
                if (expected != actual) return false;
                if (value_type(expected) != type_symbol::error || expected == "local_slot" || expected == "stack_slot") return true;
                if (layout && std::ranges::any_of(layout->groups, [&](const group& g) { return g.id.text == expected; })) return true;
                // Two namespaces may both declare an enum named cpu_feature.
                bool ambiguous = false;
                const auto base_type = declarations.resolve(inherited.file->scope, expected, ambiguous);
                const auto derived_type = declarations.resolve(arch.file.scope, actual, ambiguous);
                return !ambiguous && base_type == derived_type;
            };
            if (parent.parameters.size() != child.parameters.size()) return false;
            if (parent.result.has_value() != child.result.has_value()) return false;
            if (parent.result && !same_type(parent.result->text, child.result->text)) return false;
            for (std::size_t i = 0; i < child.parameters.size(); ++i) {
                const auto& expected = parent.parameters[i].type.text;
                const auto& type = child.parameters[i].type.text;
                if (layout && expected == "register[]") {
                    if (!std::ranges::any_of(layout->groups, [&](const group& g) { return g.id.text == type; })) return false;
                } else if (layout && expected == "data_type") {
                    if (!width(type)) return false;
                } else if (!same_type(expected, type)) {
                    return false;
                }
            }
            return true;
        }

        void inherit_members(const declaration_index& declarations, definition& arch, const definition* base) {
            const auto& syntax = arch.syntax;
            const bool contract = std::ranges::any_of(syntax.hooks, [](const hook& h) { return !h.code.function; });
            const bool storage = syntax.data_bits || syntax.program_bits || syntax.stack_bits || syntax.stack_limit || syntax.local_limit ||
                                 !syntax.groups.empty() || !syntax.registers.empty();
            if (contract && (storage || (base && base->layout))) reject(arch.file, syntax.id, msg::machine_abstract);
            if (base) {
                if (base->layout && storage) reject(arch.file, syntax.id, msg::machine_inherited_layout);
                arch.layout = base->layout;
                arch.kind = base->kind;
                arch.members = base->members;
                arch.parent = base;
            }
            if (!contract && !arch.layout) arch.layout = &arch;
            std::set<std::string> declared;
            for (const auto& h : syntax.hooks) {
                // A register storage contract can be specialized once for each
                // register width. A derived target replaces only the matching form.
                const bool specialized = !contract && arch.kind != architecture_kind::stack && is_storage_hook(h.id.text);
                const auto key = specialized ? signature(h) : h.id.text;
                if (!declared.insert(key).second) reject(arch.file, h.id, msg::machine_duplicate);
                auto prior = arch.members.find(key);
                if (specialized && prior == arch.members.end()) prior = arch.members.find(h.id.text);
                if (prior != arch.members.end()) {
                    const auto& parent = *prior->second.syntax;
                    if (parent.is_final) reject(arch.file, h.id, msg::machine_final);
                    const bool match = matches(declarations, prior->second, arch, h);
                    // A concrete register operation can provide its own two-
                    // or three-register form in place of a selection member.
                    if (!h.overrides && (match || !selection_contract(parent))) reject(arch.file, h.id, msg::machine_override);
                    if (h.overrides && !match) reject(arch.file, h.id, msg::machine_no_override);
                } else if (h.overrides) {
                    reject(arch.file, h.id, msg::machine_no_override);
                }
                if (contract) {
                    if (h.code.function || h.is_final) reject(arch.file, h.id, msg::machine_abstract);
                    std::set<std::string> names;
                    for (const auto& param : h.parameters) {
                        if (!names.insert(param.id.text).second) reject(arch.file, param.id, msg::machine_duplicate);
                        const auto& type = param.type.text;
                        if (value_type(type) != type_symbol::error || type == "data_type") continue;
                        if (type != "local_slot" && type != "stack_slot" && type != "register[]") {
                            bool ambiguous = false;
                            if (is_enum_type(declarations.resolve(arch.file.scope, type, ambiguous))) continue;
                            reject(arch.file, param.type, ambiguous ? msg::ambiguous_name : msg::machine_operand);
                        }
                        const auto model = type == "local_slot" ? architecture_kind::stack : architecture_kind::registers;
                        if (arch.kind && arch.kind != model) reject(arch.file, param.type, msg::machine_model);
                        arch.kind = model;
                    }
                }
                arch.members.insert_or_assign(key, member{ &arch.file, &h });
            }
            if (contract) return;
            if (!arch.kind) arch.kind = architecture_kind::registers;
            // Keep optional arithmetic signatures for overrides in derived targets.
            for (const auto& [key, item] : arch.members) {
                if (arch.kind == architecture_kind::registers && is_storage_hook(key)) continue;
                if (!item.syntax->code.function && !selection_contract(*item.syntax)) reject(arch.file, { key, syntax.id.span }, msg::machine_missing);
            }
        }

        struct form {
            const instruction& syntax;
        };

        class binder {
            const declaration_index& declarations;
            definition& arch;
            compilation_unit_result* member_file;
            std::map<std::string, form> forms;
            std::map<std::string, register_storage> registers;
            std::map<std::string, register_array> groups;
            std::set<std::size_t> extended_writes;
            std::set<std::string> temporary_groups;
            std::vector<register_storage> allocation_views;
            target result;

            void declare_register(const register_declaration& reg) {
                auto& file = arch.layout->file;
                register_storage physical{ reg.id.text, 0, reg.bits, reg.encoding };
                physical.extent = reg.extent;
                if (reg.alias) {
                    const auto& slice = *reg.alias;
                    const auto parent = registers.find(slice.parent.text);
                    if (parent == registers.end()) reject(file, slice.parent, msg::machine_register);
                    const auto& base = parent->second;
                    if (base.extent == register_extent::matrix) reject(file, reg.id, msg::machine_register);
                    if (slice.begin >= slice.end || slice.end > base.end - base.begin) reject(file, reg.id, msg::machine_register);
                    physical = { base.root, base.begin + slice.begin, base.begin + slice.end, reg.encoding };
                    if (!slice.begin) physical.parent_end = base.end;
                }
                if (reg.mode) {
                    physical.mode = resolve_mode(declarations, file, *reg.mode, physical.parent_end.has_value());
                    if (physical.mode != write_mode::preserving && !physical.parent_end)
                        reject(file, reg.id, msg::machine_write_slice, write_error{write_error::invalid_slice, reg.mode->expression});
                }
                if (!registers.emplace(reg.id.text, physical).second) reject(file, reg.id, msg::machine_duplicate);
            }

            void declare_group(const group& syntax) {
                auto& file = arch.layout->file;
                const auto* value = file.expression_for(syntax.initializer);
                if (!value || value->type == type_symbol::error) throw invalid_declaration{};
                if (value->type != array_of(type_symbol::register_value)) reject(file, syntax.id, msg::machine_register_array);
                const auto* array = std::get_if<constant_array>(&value->constant);
                if (!array) throw invalid_declaration{};
                const auto& key = syntax.id.text;
                if (registers.contains(key) || groups.contains(key)) reject(file, syntax.id, msg::machine_duplicate);
                const bool reserved = key == "stack_slot" || key == "local_slot" || key == "data_type" || key == "register";
                if (reserved || value_type(key) != type_symbol::error) reject(file, syntax.id, msg::machine_array_name);
                register_array group;
                std::set<unsigned> encodings;
                const auto& initializer = file.syntax.tree[syntax.initializer];
                const auto* literal = std::get_if<array_expression>(&initializer.value);
                for (std::size_t i = 0; i < (*array)->elements.size(); ++i) {
                    const auto index = std::get<register_literal>((*array)->elements[i]).index;
                    auto member = arch.layout->syntax.registers.at(index).id;
                    member.span = literal ? file.syntax.tree[literal->elements[i]].span : initializer.span;
                    const auto reg = registers.find(member.text);
                    if (reg == registers.end() || !reg->second.encoding) reject(file, member, msg::machine_register);
                    const auto& physical = reg->second;
                    if (!group.members.empty() && physical.extent != group.members.front().extent) reject(file, syntax.id, msg::machine_group);
                    for (const auto& other : group.members) {
                        if (physical.overlaps(other)) reject(file, member, msg::machine_register);
                        if (physical.writes_into(other) || other.writes_into(physical)) {
                            reject(file, member, msg::machine_write_overlap);
                        }
                    }
                    const auto bits = physical.end - physical.begin;
                    const auto encoding = *physical.encoding;
                    if ((group.bits && bits != group.bits) || !encodings.insert(encoding).second) reject(file, syntax.id, msg::machine_group);
                    group.bits = bits;
                    group.encoding_bits = std::max(group.encoding_bits, static_cast<unsigned>(std::bit_width(encoding)));
                    group.members.push_back(physical);
                    group.declarations.push_back(index);
                }
                if (group.members.empty()) reject(file, syntax.id, msg::machine_group);
                groups.emplace(key, std::move(group));
            }

            void select_registers() {
                auto& file = std::get<register_file>(result.storage);
                const auto& layout = arch.layout->syntax;
                for (const auto& [key, reg] : registers) file.widths.emplace(key, reg.end - reg.begin);
                for (const auto& [key, array] : groups) {
                    file.widths.emplace(key, array.bits);
                    auto& members = file.members[key];
                    for (const auto index : array.declarations) members.insert(layout.registers[index].id.text);
                }

                std::map<std::size_t, std::size_t> positions;
                for (const auto& [key, item] : arch.members) {
                    const auto& copy = *item.syntax;
                    if (!copy.code.function || copy.id.text != "copy") continue;
                    if (copy.parameters.size() != 2) reject(*item.file, copy.id, msg::machine_hook);
                    const auto& name = copy.parameters.front().type;
                    const auto found = groups.find(name.text);
                    if (found == groups.end() || found->second.members.size() < 2 || found->second.bits > 64) reject(*item.file, name, msg::machine_copy_array);
                    const auto& group = found->second;
                    if (group.members.front().extent != register_extent::fixed) reject(*item.file, name, msg::machine_copy_array);
                    if (!file.banks.emplace(group.bits, register_bank{ name.text }).second) reject(*item.file, name, msg::machine_duplicate_width);

                    for (const auto index : group.declarations) {
                        const auto& reg = layout.registers[index];
                        const auto position = file.locations.size();
                        positions.emplace(index, position);
                        file.locations.push_back({ *reg.encoding, group.bits });
                        file.choices[reg.id.text] = { position };
                        auto& view = allocation_views.emplace_back(registers.at(reg.id.text));
                        if (extended_writes.contains(index)) view.mode = write_mode::undefined_upper;
                    }
                }
                if (file.banks.empty()) reject(arch.file, { "copy", arch.syntax.id.span }, msg::machine_missing);
                for (const auto& [name, array] : groups) {
                    auto& choices = file.choices[name];
                    for (const auto index : array.declarations) {
                        if (const auto match = positions.find(index); match != positions.end()) choices.push_back(match->second);
                    }
                }
                const auto allocated = file.locations.size();
                // Temporaries can use a dedicated register class that never
                // needs a spill representation, such as a vector predicate.
                for (const auto& name : temporary_groups) {
                    const auto& group = groups.at(name);
                    auto& choices = file.temporary_choices[name];
                    for (const auto index : group.declarations) {
                        const auto [position, added] = positions.emplace(index, file.locations.size());
                        choices.push_back(position->second);
                        if (!added) continue;
                        const auto& reg = layout.registers[index];
                        file.locations.push_back({ *reg.encoding, group.bits });
                        auto& view = allocation_views.emplace_back(registers.at(reg.id.text));
                        if (extended_writes.contains(index)) view.mode = write_mode::undefined_upper;
                    }
                }
                // Aliasing depends on the underlying storage and the effects of
                // writes, even when the views use different instruction encodings.
                for (std::size_t i = 0; i < allocation_views.size(); ++i) {
                    const auto& view = allocation_views[i];
                    file.locations[i].conflicts.push_back(i);
                    for (std::size_t j = 0; j < i; ++j) {
                        const auto& other = allocation_views[j];
                        if (!view.writes_into(other) && !other.writes_into(view)) continue;
                        if (i < allocated && file.locations[i].bits == file.locations[j].bits) {
                            const auto& group = file.banks.at(file.locations[i].bits).group;
                            reject(arch.layout->file, { group, layout.id.span }, msg::machine_write_overlap);
                        }
                        file.locations[i].conflicts.push_back(j);
                        file.locations[j].conflicts.push_back(i);
                    }
                }
            }

            void check_implicit(compilation_unit_result& file, const std::vector<name>& names, bool writes) const {
                std::set<std::string> seen;
                for (const auto& id : names) {
                    const auto reg = registers.find(id.text);
                    if (reg == registers.end() || !seen.insert(id.text).second) reject(file, id, msg::machine_register);
                    const auto& implicit = reg->second;
                    for (const auto& allocated : allocation_views) {
                        if (implicit.overlaps(allocated)) reject(file, id, msg::machine_register);
                        if (allocated.writes_into(implicit) || (writes && implicit.writes_into(allocated))) {
                            reject(file, id, msg::machine_write_overlap);
                        }
                    }
                }
            }

            void index_implicit_writes() {
                auto& file = std::get<register_file>(result.storage);
                std::set<std::string> invalidated;
                for (const auto& [key, effects] : result.effects) {
                    for (const auto& id : effects.invalidates) invalidated.insert(id.text);
                }
                for (const auto& id : invalidated) {
                    const auto& written = registers.at(id);
                    for (const auto& [name, reg] : registers) {
                        if (written.writes_into(reg)) file.mutable_implicit.insert(name);
                    }
                }
            }

            void bind_write_overrides(compilation_unit_result& file, const instruction& ins, instruction_effects& effects) {
                for (std::size_t i = 0; i < ins.operands.size(); ++i) {
                    const auto& arg = ins.operands[i];
                    if (!arg.mode) continue;
                    const auto group = groups.find(arg.type.text);
                    if (arg.direction == access::input || group == groups.end())
                        reject(file, arg.id, msg::machine_write_operand, write_error{group == groups.end() ? write_error::invalid_operand : write_error::input_register, arg.mode->expression});
                    const auto mode = resolve_mode(declarations, file, *arg.mode);
                    effects.write_overrides.emplace(i, mode);
                    if (mode == write_mode::preserving) continue;
                    for (const auto& reg : group->second.members) {
                        if (!reg.parent_end) reject(file, arg.id, msg::machine_write_slice, write_error{write_error::invalid_slice, arg.mode->expression});
                        for (const auto& other : group->second.members) {
                            if (&reg != &other && reg.overlaps_until(other, *reg.parent_end))
                                reject(file, arg.id, msg::machine_write_overlap, write_error{write_error::overlaps, arg.mode->expression});
                        }
                    }
                    const auto& members = group->second.declarations;
                    extended_writes.insert(members.begin(), members.end());
                }
            }

            struct operand_field {
                unsigned bits;
                bool encoding;
                std::uint64_t covered = 0;
            };

            unsigned operand_bits(compilation_unit_result& file, const operand& arg) const {
                const auto& type = arg.type.text;
                if (const auto* stack = std::get_if<stack_layout>(&result.storage)) {
                    if (type == "local_slot") return std::max<unsigned>(1, std::bit_width(stack->locals - 1));
                } else {
                    if (type == "stack_slot") return 8;
                    if (const auto it = groups.find(type); it != groups.end()) return it->second.encoding_bits;
                }
                if (!width(type) || arg.direction != access::input) reject(file, arg.type, msg::machine_operand);
                return width(type);
            }

            void check_emissions(compilation_unit_result& file, const body& code) const {
                const auto& tree = file.syntax.tree;
                const auto& fn = std::get<function_declaration>(tree[*code.function].value);
                const auto block = *fn.body();
                for (auto i = block.index; i && tree.nodes[i - 1].span.offset >= tree[block].span.offset; --i) {
                    const auto* call = std::get_if<call_expression>(&tree.nodes[i - 1].value);
                    if (!call || call->instruction != instruction_kind::emit) continue;
                    if (call->word_bits != result.program_bits) reject(file, { "emit", call->name }, msg::machine_encoding);
                }
            }

            void check_layout(compilation_unit_result& file, const instruction& ins) const {
                check_emissions(file, ins.code);
                std::map<std::string, operand_field> fields;
                for (const auto& arg : ins.operands) {
                    const auto bits = operand_bits(file, arg);
                    if (!fields.emplace(arg.id.text, operand_field{ bits, groups.contains(arg.type.text) }).second) {
                        reject(file, arg.id, msg::machine_duplicate);
                    }
                }
                if (ins.words.empty()) return; // A computed layout has no static field map.
                for (const auto& word : ins.words) {
                    std::uint64_t occupied = word.fixed;
                    for (const auto& field : word.fields) {
                        const auto it = fields.find(field.value.text);
                        if (it == fields.end() || field.encoding != it->second.encoding) reject(file, field.value, msg::machine_operand);
                        auto& arg = it->second;
                        const auto range = field.range.value_or(bit_range{ 0, arg.bits });
                        if (range.begin >= range.end || range.end > arg.bits) reject(file, field.value, msg::machine_encoding);
                        if (field.shift >= 32 || range.end - range.begin > word.bits || field.shift + range.end - range.begin > word.bits) {
                            file.binding_diagnostics.push_back({ field.value.span, file.syntax.language(msg::machine_field) });
                            throw invalid_declaration{};
                        }
                        const auto mask = (std::uint64_t{1} << (range.end - range.begin)) - 1;
                        if (occupied & (mask << field.shift)) reject(file, field.value, msg::machine_encoding);
                        occupied |= mask << field.shift;
                        arg.covered |= mask << range.begin;
                    }
                    if (word.bits != result.program_bits || (occupied >> word.bits)) reject(file, ins.id, msg::machine_encoding);
                }
                for (const auto& arg : ins.operands) {
                    const auto& field = fields.at(arg.id.text);
                    if (field.covered != (UINT64_MAX >> (64 - field.bits))) reject(file, arg.id, msg::machine_encoding);
                }
            }

            void bind_constraints(compilation_unit_result& file, const instruction& ins, instruction_effects& effects) {
                auto position = [&](const name& id) {
                    const auto found = std::ranges::find(ins.operands, id.text, [](const operand& p) { return p.id.text; });
                    if (found == ins.operands.end() || !groups.contains(found->type.text)) reject(file, id, msg::machine_constraint);
                    return static_cast<std::size_t>(found - ins.operands.begin());
                };
                for (std::size_t i = 0; i < ins.operands.size(); ++i) {
                    const auto& arg = ins.operands[i];
                    effects.directions.push_back(arg.direction);
                    if (arg.early) effects.early.insert(i);
                    if (arg.direction != access::temporary && !arg.early) continue;
                    if (!groups.contains(arg.type.text)) reject(file, arg.type, msg::machine_constraint);
                    if (arg.direction == access::temporary) temporary_groups.insert(arg.type.text);
                }
                for (const auto& rule : ins.constraints) {
                    const auto first = position(rule.first);
                    const auto second = position(rule.second);
                    if (first == second || !std::has_single_bit(rule.alignment)) reject(file, rule.first, msg::machine_constraint);
                    if (rule.kind == constraint_kind::consecutive && ins.operands[first].type.text != ins.operands[second].type.text) {
                        reject(file, rule.second, msg::machine_constraint);
                    }
                    effects.constraints.push_back({ rule.kind, first, second, rule.alignment });
                }
                for (const auto& access : ins.memory) {
                    const auto direction = ins.operands[position(access.base)].direction;
                    if ((direction != machine::access::input && direction != machine::access::update) ||
                        !access.bytes || !std::has_single_bit(access.alignment)) reject(file, access.base, msg::machine_constraint);
                }
                effects.memory = ins.memory;
            }

            void declare_instruction(compilation_unit_result& file, const instruction& ins) {
                if (const auto* layout = std::get_if<stack_layout>(&result.storage)) {
                    if (!ins.reads.empty() || !ins.invalidates.empty()) reject(file, ins.id, msg::machine_model);
                    // Infer the minimum incoming stack for an instruction that
                    // has no hook yet. A pop after a push must match that push.
                    std::vector<unsigned> produced;
                    unsigned peak = 0;
                    for (const auto& action : ins.stack) {
                        const auto bits = width(action.type.text);
                        if (!bits) reject(file, action.type, msg::machine_stack_effect);
                        if (action.push) produced.push_back(bits);
                        else if (produced.empty()) {
                            // This newly discovered input was present under
                            // every previous intermediate value.
                            ++peak;
                        } else {
                            if (produced.back() != bits) reject(file, action.type, msg::machine_stack_effect);
                            produced.pop_back();
                        }
                        peak = std::max(peak, static_cast<unsigned>(produced.size()));
                        if (peak > layout->depth) reject(file, ins.id, msg::machine_stack_overflow);
                    }
                } else {
                    if (!ins.stack.empty()) reject(file, ins.id, msg::machine_model);
                }
                instruction_effects effects{ {}, ins.stack, ins.reads, ins.invalidates };
                bind_constraints(file, ins, effects);
                bind_write_overrides(file, ins, effects);
                check_layout(file, ins);
                if (!forms.emplace(signature(ins), form{ ins }).second) reject(file, ins.id, msg::machine_duplicate);
                const auto id = file.symbol_for(*ins.code.function).value();
                result.effects.emplace(std::pair{ id.file_index, id.index }, std::move(effects));
            }

            const form& resolve(const hook& h, const invocation& call) const {
                const auto key = signature(h, call);
                if (key.empty()) reject(*member_file, h.id, msg::machine_hook);
                const auto found = forms.find(key);
                if (found == forms.end()) reject(*member_file, call.callee, msg::machine_overload);
                return found->second;
            }

            bool direct_instructions(const hook& h) const {
                return !h.calls.empty() && std::ranges::all_of(h.calls, [&](const invocation& call) {
                    return forms.contains(signature(h, call));
                });
            }

            void check_directions(const hook& h, const invocation& call, const form& ins, std::span<const access> directions) const {
                for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                    const auto& arg = call.arguments[i];
                    const auto param = std::ranges::find_if(h.parameters, [&](const operand& p) { return p.id.text == arg.text; });
                    const auto index = static_cast<std::size_t>(param - h.parameters.begin());
                    if (index >= directions.size() || ins.syntax.operands[i].direction != directions[index]) {
                        reject(*member_file, { h.id.text, arg.span }, msg::machine_hook);
                    }
                }
            }

            void bind_register_hook(const hook& h, encoded_hook& output) {
                const auto& key = h.id.text;
                const bool carry = consumes_carry(key);
                if (selection_signature(h)) {
                    output.selects_instructions = true;
                    return;
                }
                if (key == "convert") reject(*member_file, h.id, msg::machine_hook);
                std::string reg;
                unsigned bits = 0;
                if (key != "finish") {
                    const std::size_t position = key == "store" ? 1 : 0;
                    if (h.parameters.size() <= position) reject(*member_file, h.id, msg::machine_hook);
                    reg = h.parameters[position].type.text;
                    const auto group = groups.find(reg);
                    if (group == groups.end()) reject(*member_file, h.id, msg::machine_hook);
                    bits = group->second.bits;
                    const auto& banks = std::get<register_file>(result.storage).banks;
                    if (!banks.contains(bits) || banks.at(bits).group != reg) reject(*member_file, h.parameters[position].type, msg::machine_bank);
                }
                std::vector<std::string> types;
                std::vector<access> directions;
                if (binary(key) || carry) {
                    if (h.parameters.size() == 3) {
                        types = { reg, reg, reg };
                        directions = { access::output, access::input, access::input };
                    } else {
                        types = { reg, reg };
                        directions = { access::update, access::input };
                    }
                } else if (key != "finish") {
                    directions = { access::output, access::input };
                    if (key == "copy") types = { reg, reg };
                    else if (key == "load") types = { reg, "stack_slot" };
                    else if (key == "store") types = { "stack_slot", reg };
                    else if (key == "materialize") types = { reg, "uint" + std::to_string(bits) };
                    else reject(*member_file, h.id, msg::machine_hook);
                }
                if (h.parameters.size() != types.size()) reject(*member_file, h.id, msg::machine_hook);
                for (std::size_t i = 0; i < types.size(); ++i) {
                    if (h.parameters[i].type.text != types[i]) reject(*member_file, h.id, msg::machine_hook);
                }
                if (h.calls.size() != 1 || !direct_instructions(h)) return;
                const auto& call = h.calls.front();
                const auto& ins = resolve(h, call);
                // Spill and reload may occur between any two lanes of a carry chain.
                if (key != "finish" && !carry) {
                    const auto& state = std::get<register_file>(result.storage).mutable_implicit;
                    for (const auto& read : ins.syntax.reads) {
                        if (state.contains(read.text)) reject(*member_file, h.id, msg::machine_hook);
                    }
                }
                if (key != "finish" && !binary(key) && !carry && !ins.syntax.invalidates.empty()) reject(*member_file, h.id, msg::machine_hook);
                if (call.arguments.size() != types.size()) reject(*member_file, h.id, msg::machine_hook);
                check_directions(h, call, ins, directions);
            }

            void bind_stack_hook(const hook& h, encoded_hook& output, const stack_layout& layout) const {
                const auto& key = h.id.text;
                const bool reads_local = key == "load";
                const bool writes_local = key == "store";
                const bool constant = key == "materialize";
                const bool returns = key == "finish";
                if (reads_local || writes_local || constant) {
                    const auto type = constant ? "uint32" : "local_slot";
                    if (h.parameters.size() != 1 || h.parameters.front().type.text != type) reject(*member_file, h.id, msg::machine_hook);
                } else if (!h.parameters.empty() || (!binary(key) && !returns)) {
                    reject(*member_file, h.id, msg::machine_hook);
                }

                const auto inputs = binary(key) ? 2u : (writes_local || returns) ? 1u : 0u;
                const auto outputs = writes_local || returns ? 0u : 1u;
                output.inputs = inputs;
                output.outputs = outputs;
                if (!direct_instructions(h)) return;
                std::vector<unsigned> stack(inputs, 32);
                output.stack_peak = inputs;
                const access directions[] = { writes_local ? access::output : access::input };
                for (const auto& call : h.calls) {
                    const auto& ins = resolve(h, call);
                    check_directions(h, call, ins, directions);
                    for (const auto& action : ins.syntax.stack) {
                        const auto bits = width(action.type.text);
                        if (action.push) {
                            stack.push_back(bits);
                            output.stack_peak = std::max(output.stack_peak, static_cast<unsigned>(stack.size()));
                        } else {
                            if (stack.empty()) reject(*member_file, call.callee, msg::machine_stack_underflow);
                            if (stack.back() != bits) reject(*member_file, call.callee, msg::machine_stack_effect);
                            stack.pop_back();
                        }
                    }
                }
                if (output.stack_peak > layout.depth) reject(*member_file, h.id, msg::machine_stack_overflow);
                if (stack.size() != outputs || (outputs && stack.back() != 32)) reject(*member_file, h.id, msg::machine_stack_effect);
            }

            void bind_hook(const hook& h) {
                if (h.result && h.result->text != "void") reject(*member_file, h.id, msg::machine_hook);
                const auto id = member_file->symbol_for(*h.code.function).value();
                encoded_hook output{ h.parameters.size(), id };
                auto* hooks = &result.hooks;
                if (const auto* stack = std::get_if<stack_layout>(&result.storage)) {
                    bind_stack_hook(h, output, *stack);
                } else {
                    bind_register_hook(h, output);
                    if (is_storage_hook(h.id.text)) {
                        const auto& type = h.parameters[h.id.text == "store" ? 1 : 0].type.text;
                        hooks = &std::get<register_file>(result.storage).banks.at(groups.at(type).bits).hooks;
                    }
                }
                const auto [it, added] = hooks->emplace(h.id.text, output);
                if (!added) reject(*member_file, h.id, msg::machine_duplicate);
                if (!it->second.selects_instructions && h.calls.size() == 1 && h.calls.front().callee.text == h.id.text && !direct_instructions(h)) {
                    reject(*member_file, h.id, msg::machine_hook);
                }
            }

            void check_carry(std::string_view first, std::string_view next) const {
                if (!result.hooks.contains(first)) return;
                if (!result.hooks.contains(next)) return; // Only multi-lane uses need the carry member.
                for (const auto key : { first, next }) {
                    const auto& h = *arch.members.find(key)->second.syntax;
                    if (h.calls.size() != 1 || !direct_instructions(h)) return;
                }
                auto instruction_for = [&](std::string_view key) -> const instruction& {
                    const auto found = arch.members.find(key);
                    if (found == arch.members.end()) reject(arch.file, { std::string(key), arch.syntax.id.span }, msg::machine_missing);
                    const auto& h = *found->second.syntax;
                    return resolve(h, h.calls.front()).syntax;
                };
                const auto& low = instruction_for(first);
                const auto& high = instruction_for(next);
                auto writes = [](const instruction& op, const name& reg) {
                    return std::ranges::any_of(op.invalidates, [&](const name& id) { return id.text == reg.text; });
                };
                bool reads_carry = false;
                for (const auto& reg : high.reads) {
                    if (!std::get<register_file>(result.storage).mutable_implicit.contains(reg.text)) continue;
                    reads_carry = true;
                    if (!writes(low, reg) || !writes(high, reg)) reject(arch.file, { std::string(next), arch.syntax.id.span }, msg::machine_carry);
                }
                if (!reads_carry) reject(arch.file, { std::string(next), arch.syntax.id.span }, msg::machine_carry);
            }

        public:
            binder(const declaration_index& declarations, definition& arch) : declarations(declarations), arch(arch), member_file(&arch.file), result{ arch.layout->syntax.data_bits, arch.layout->syntax.program_bits } {}

            target bind() {
                const auto& syntax = arch.layout->syntax;
                const bool stack = arch.kind == architecture_kind::stack;
                if (stack) {
                    if (syntax.stack_bits || !syntax.registers.empty() || !syntax.groups.empty()) reject(arch.file, syntax.id, msg::machine_model);
                    const stack_layout layout{ syntax.stack_limit.value_or(256), syntax.local_limit.value_or(256) };
                    if (!result.data_bits) result.data_bits = 32;
                    if (!result.program_bits || result.data_bits != 32 || !layout.depth || layout.depth > 65536 || !layout.locals || layout.locals > 65536) {
                        reject(arch.file, syntax.id, msg::machine_stack_layout);
                    }
                    result.storage = layout;
                } else {
                    if (syntax.stack_limit || syntax.local_limit) reject(arch.file, syntax.id, msg::machine_model);
                    auto& file = std::get<register_file>(result.storage);
                    file.stack_bits = syntax.stack_bits ? syntax.stack_bits : result.data_bits;
                    auto valid_width = [](unsigned bits) { return bits == 8 || bits == 16 || bits == 32 || bits == 64; };
                    if (!result.program_bits || !valid_width(result.data_bits) || !valid_width(file.stack_bits)) {
                        reject(arch.file, syntax.id, msg::machine_layout);
                    }
                    for (const auto& reg : syntax.registers) declare_register(reg);
                    for (const auto& group : syntax.groups) declare_group(group);
                }
                std::vector<const definition*> lineage;
                for (const definition* owner = &arch; owner; owner = owner->parent) lineage.push_back(owner);
                for (auto it = lineage.rbegin(); it != lineage.rend(); ++it) {
                    for (const auto& [file, ins] : (*it)->instructions) declare_instruction(*file, *ins);
                }
                // A later instruction may widen the write footprint of the
                // allocation group. Check implicit state only after all forms.
                if (!stack) {
                    select_registers();
                    for (const auto* owner : lineage) {
                        for (const auto& [file, ins] : owner->instructions) {
                            check_implicit(*file, ins->reads, false);
                            check_implicit(*file, ins->invalidates, true);
                        }
                    }
                    index_implicit_writes();
                }
                for (const auto& [key, item] : arch.members) {
                    if (!item.syntax->code.function) continue;
                    for (const auto& param : item.syntax->parameters) {
                        const auto& type = param.type.text;
                        if (stack && type == "operand") reject(*item.file, param.type, msg::machine_model);
                        if (groups.contains(type) || type == (stack ? "local_slot" : "stack_slot")) continue;
                        if (type == "stack_slot" || type == "local_slot" || value_type(type) == type_symbol::void_type) reject(*item.file, param.type, msg::machine_operand);
                    }
                    check_emissions(*item.file, item.syntax->code);
                    result.members.emplace(key, item.file->symbol_for(*item.syntax->code.function).value());
                }
                for (const auto& [key, item] : arch.members) {
                    if (!item.syntax->code.function || !is_machine_operation(*arch.kind, item.syntax->id.text)) continue;
                    member_file = item.file;
                    bind_hook(*item.syntax);
                }
                if (!result.hooks.contains("finish")) reject(arch.file, { "finish", arch.syntax.id.span }, msg::machine_missing);
                if (!stack) {
                    for (const auto& [bits, bank] : std::get<register_file>(result.storage).banks) {
                        for (const auto* required : { "load", "store", "materialize" }) {
                            if (bank.hooks.contains(required)) continue;
                            reject(arch.file, { required + std::string("(") + bank.group + ")", arch.syntax.id.span }, msg::machine_missing);
                        }
                    }
                    check_carry("add", "add_carry");
                    check_carry("subtract", "subtract_borrow");
                    std::get<register_file>(result.storage).registers = std::move(registers);
                }
                return std::move(result);
            }
        };
    }

    type_symbol value_type(std::string_view name) {
        if (name == "operand") return type_symbol::machine_operand;
        if (const auto builtin = lookup_type(name); builtin != type_symbol::error) return builtin;
        for (const auto prefix : { std::string_view("uint"), std::string_view("int") }) {
            if (!name.starts_with(prefix)) continue;
            unsigned bits = 0;
            const auto end = name.data() + name.size();
            const auto parsed = std::from_chars(name.data() + prefix.size(), end, bits);
            if (parsed.ec == std::errc{} && parsed.ptr == end) return integer_type(bits, prefix == "uint");
        }
        return type_symbol::error;
    }

    type_symbol lookup_record(const compilation_context& context, std::string_view target, std::string_view name) {
        for (auto remaining = context.machine_functions.size(); remaining && !target.empty(); --remaining) {
            const auto owner = context.machine_functions.find(target);
            if (owner == context.machine_functions.end()) break;
            const auto& scope = owner->second;
            const auto found = scope.records.find(name);
            if (found != scope.records.end()) return found->second;
            target = scope.base;
        }
        return type_symbol::error;
    }

    static void index_records(compilation_context& context) {
        context.machine_records.clear();
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            auto& file = context.files[i];
            auto duplicate = [&](const name& id) {
                file.binding_diagnostics.push_back({ id.span, file.syntax.language(msg::machine_duplicate, id.text) });
            };
            for (const auto& arch : file.syntax.machines.architectures) {
                auto& scope = context.machine_functions.at(arch.id.text);
                for (const auto& structure : arch.records) {
                    const auto& id = structure.id;
                    if (id.text.empty()) continue;
                    const auto type = static_cast<type_symbol>(first_machine_record + context.machine_records.size());
                    if (value_type(id.text) != type_symbol::error || lookup_register_array(context, arch.id.text, id.text) ||
                        std::ranges::any_of(arch.hooks, [&](const hook& member) { return member.id.text == id.text; }) ||
                        !scope.records.emplace(id.text, type).second) {
                        duplicate(id);
                        continue;
                    }
                    auto& record = context.machine_records.emplace_back(record_definition{ i, arch.id.text, structure, {} });
                    std::set<std::string_view> names;
                    for (const auto& field : structure.fields) {
                        if (!names.emplace(field.id.text).second) duplicate(field.id);
                        const auto& name = field.type;
                        auto field_type = value_type(name.text);
                        if (lookup_register_array(context, arch.id.text, name.text)) field_type = type_symbol::register_value;
                        if (field_type == type_symbol::error) {
                            bool ambiguous = false;
                            field_type = context.declarations.resolve(file.scope, name.text, ambiguous);
                        }
                        if (field_type == type_symbol::error || field_type == type_symbol::void_type || field_type == type_symbol::machine_operand) {
                            file.binding_diagnostics.push_back({ name.span, file.syntax.language(msg::machine_record_type, name.text) });
                            field_type = type_symbol::error;
                        }
                        record.field_types.push_back(field_type);
                    }
                }
            }
        }
        for (const auto& record : context.machine_records) {
            const auto& base = context.machine_functions.at(record.target).base;
            const auto& id = record.syntax.id;
            if (!is_machine_record(lookup_record(context, base, id.text))) continue;
            auto& file = context.files[record.file_index];
            file.binding_diagnostics.push_back({ id.span, file.syntax.language(msg::machine_duplicate, id.text) });
        }
    }

    static void bind_member_signature(compilation_context& context, compilation_unit_result& file, const architecture& arch, const hook& member, symbol_id id) {
        const auto& parameters = std::get<function_symbol>(context[id].value).parameters;
        for (std::size_t i = 0; i < parameters.size(); ++i) {
            auto& type = std::get<parameter_symbol>(file.symbols[parameters[i].index].value).type;
            if (type != type_symbol::error) continue;
            const auto& name = member.parameters[i].type;
            if (name.text == "stack_slot" || name.text == "local_slot" || lookup_register_array(context, arch.id.text, name.text)) {
                type = integer_type(32, true);
                continue;
            }
            type = lookup_record(context, arch.id.text, name.text);
            if (is_machine_record(type)) continue;
            bool ambiguous = false;
            type = context.declarations.resolve(file.scope, name.text, ambiguous);
            if (type == type_symbol::error) {
                file.binding_diagnostics.push_back({ name.span, file.syntax.language(ambiguous ? msg::ambiguous_name : msg::machine_operand, name.text) });
            }
        }
    }

    void index_functions(compilation_context& context) {
        context.machine_functions.clear();
        context.instructions.clear();
        for (const auto& file : context.files) {
            for (const auto& arch : file.syntax.machines.architectures) {
                auto& index = context.machine_functions[arch.id.text];
                if (arch.base) index.base = arch.base->text;
                // A derived architecture inherits the enum of the layout it
                // uses, even when its own file has a different namespace.
                if (arch.program_bits) {
                    const auto type = context.declarations.types.find(qualify(file.scope.name, "cpu_feature"));
                    if (type != context.declarations.types.end()) index.cpu_feature = type->second;
                }
                for (const auto& reg : arch.registers) {
                    if (const auto id = file.symbol_for(reg.declaration)) index.registers.emplace(reg.id.text, *id);
                }
                for (const auto& array : arch.groups) {
                    if (const auto id = file.symbol_for(array.declaration)) index.register_arrays.emplace(array.id.text, *id);
                }
            }
        }
        index_records(context);
        for (auto& file : context.files) {
            for (const auto& arch : file.syntax.machines.architectures) {
                auto& index = context.machine_functions.at(arch.id.text);
                for (const auto& h : arch.hooks) {
                    if (!h.code.function) continue;
                    if (const auto id = file.symbol_for(*h.code.function)) {
                        bind_member_signature(context, file, arch, h, *id);
                        index.functions[h.id.text].push_back(*id);
                    }
                }
            }
            for (std::size_t i = 0; i < file.syntax.machines.instructions.size(); ++i) {
                const auto& ins = file.syntax.machines.instructions[i];
                if (!ins.code.function) continue;
                if (const auto id = file.symbol_for(*ins.code.function)) {
                    context.machine_functions[ins.target.text].functions[ins.id.text].push_back(*id);
                    context.instructions[qualify(file.scope.name, ins.id.text)].push_back({ *id, i });
                }
            }
        }
    }

    type_symbol cpu_feature_type(const compilation_context& context, std::string_view target) {
        for (auto remaining = context.machine_functions.size(); remaining && !target.empty(); --remaining) {
            const auto owner = context.machine_functions.find(target);
            if (owner == context.machine_functions.end()) break;
            const auto& scope = owner->second;
            if (scope.cpu_feature != type_symbol::error) return scope.cpu_feature;
            target = scope.base;
        }
        return type_symbol::error;
    }

    static std::optional<symbol_id> lookup_storage(const compilation_context& context, std::string_view target, std::string_view name, auto table) {
        for (auto remaining = context.machine_functions.size(); remaining && !target.empty(); --remaining) {
            const auto owner = context.machine_functions.find(target);
            if (owner == context.machine_functions.end()) break;
            const auto& scope = owner->second;
            const auto& entries = scope.*table;
            if (const auto it = entries.find(name); it != entries.end()) return it->second;
            target = scope.base;
        }
        return std::nullopt;
    }

    std::optional<symbol_id> lookup_register_array(const compilation_context& context, std::string_view target, std::string_view name) {
        return lookup_storage(context, target, name, &overload_set::register_arrays);
    }

    std::optional<symbol_id> lookup_register(const compilation_context& context, std::string_view target, std::string_view name) {
        return lookup_storage(context, target, name, &overload_set::registers);
    }

    std::string member_key(std::string_view name, const function_declaration& fn) {
        std::string key(name);
        if (is_storage_hook(name)) {
            for (const auto& p : fn.parameters) key += ":" + p.machine_type;
        }
        return key;
    }

    std::vector<symbol_id> lookup(const compilation_context& context, std::string_view target, std::string_view name) {
        std::vector<symbol_id> candidates;
        std::set<std::string> members;
        for (auto remaining = context.machine_functions.size(); remaining && !target.empty(); --remaining) {
            const auto owner = context.machine_functions.find(target);
            if (owner == context.machine_functions.end()) break;
            const auto& scope = owner->second;
            if (const auto it = scope.functions.find(name); it != scope.functions.end()) {
                for (const auto id : it->second) {
                    const auto& fn = context.function_syntax(id);
                    if (!fn.is_instruction && !members.insert(member_key(name, fn)).second) continue;
                    candidates.push_back(id);
                }
            }
            target = scope.base;
        }
        return candidates;
    }

    void bind_declarations(compilation_context& context) {
        context.machines.clear();
        std::map<std::string, definition> definitions;
        for (auto& file : context.files) {
            for (const auto& arch : file.syntax.machines.architectures) {
                if (!definitions.emplace(arch.id.text, definition{ file, arch }).second) {
                    file.binding_diagnostics.push_back({ arch.id.span, file.syntax.language(msg::machine_duplicate, arch.id.text) });
                }
            }
        }
        for (auto& file : context.files) {
            for (const auto& ins : file.syntax.machines.instructions) {
                const auto owner = definitions.find(ins.target.text);
                if (owner == definitions.end()) {
                    file.binding_diagnostics.push_back({ ins.target.span, file.syntax.language(msg::machine_unknown, ins.target.text) });
                } else {
                    owner->second.instructions.emplace_back(&file, &ins);
                }
            }
        }
        // Bind parents first, independently of source order. Even an invalid
        // parent is visited, so only inheritance cycles remain unvisited.
        std::vector<definition*> ready;
        for (auto& [key, arch] : definitions) {
            const auto& base = arch.syntax.base;
            if (!base) {
                ready.push_back(&arch);
            } else if (auto it = definitions.find(base->text); it != definitions.end()) {
                it->second.derived.push_back(&arch);
            } else {
                arch.file.binding_diagnostics.push_back({ base->span, arch.file.syntax.language(msg::machine_unknown, base->text) });
                ready.push_back(&arch);
            }
        }
        for (std::size_t i = 0; i < ready.size(); ++i) {
            auto& arch = *ready[i];
            ready.insert(ready.end(), arch.derived.begin(), arch.derived.end());
            const auto& base = arch.syntax.base;
            if (!arch.syntax.complete || (base && (!definitions.contains(base->text) || !definitions.at(base->text).bound))) continue;
            try {
                inherit_members(context.declarations, arch, base ? &definitions.at(base->text) : nullptr);
                if (arch.layout) {
                    auto machine = binder(context.declarations, arch).bind();
                    machine.architecture = arch.syntax.id.text;
                    context.machines.emplace(arch.syntax.id.text, std::move(machine));
                } else if (!arch.instructions.empty()) {
                    const auto& [file, ins] = arch.instructions.front();
                    reject(*file, ins->target, msg::machine_not_concrete);
                }
                arch.bound = true;
            } catch (const invalid_declaration&) {
                // Keep unrelated architectures available in incomplete editor buffers.
            }
        }
        if (ready.size() == definitions.size()) return;
        std::set<const definition*> visited(ready.begin(), ready.end());
        for (const auto& [key, arch] : definitions) {
            if (visited.contains(&arch)) continue;
            const auto& base = *arch.syntax.base;
            arch.file.binding_diagnostics.push_back({ base.span, arch.file.syntax.language(msg::machine_cycle, base.text) });
        }
    }
}
