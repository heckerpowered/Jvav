#include <code_analysis/assembly.h>
#include <code_analysis/flow/closures.h>
#include <code_generation/fixed_division.h>
#include <code_generation/process_entry.h>
#include <code_generation/machine.h>
#include <code_generation/machine/calls.h>
#include <code_generation/machine/instructions.h>
#include <code_generation/machine/liveness.h>
#include <messages.h>

#include <algorithm>
#include <bit>
#include <stdexcept>
#include <utility>

namespace mamba::machine {
    namespace {
        cpu_feature_set resolve_features(const compilation_context& context, std::string_view architecture, std::span<const std::string_view> names, const language_pack& language) {
            cpu_feature_set result{ cpu_feature_type(context, architecture) };
            if (!is_enum_type(result.type)) {
                if (!names.empty()) throw std::invalid_argument(language(msg::machine_unknown_feature, architecture, names.front()));
                return result;
            }
            const auto& members = context.declarations.definition(result.type).members;
            result.enabled.resize(members.size());
            for (const auto name : names) {
                const auto member = std::ranges::find(members, name);
                if (member == members.end()) throw std::invalid_argument(language(msg::machine_unknown_feature, architecture, name));
                result.enabled[member - members.begin()] = true;
            }
            return result;
        }

        unsigned component_bits(const target& machine, unsigned width) {
            if (const auto* file = std::get_if<register_file>(&machine.storage)) return file->component_bits(width);
            return 32;
        }

        unsigned scalar_width(type_symbol type) {
            if (type == type_symbol::real) return 64;
            if (type == type_symbol::boolean || is_enum_type(type)) return 32;
            return integer_width(type);
        }

        bool supports_scalar(type_symbol type, const target& machine) {
            if (std::holds_alternative<stack_layout>(machine.storage)) return type == type_symbol::integer;
            const auto bits = scalar_width(type);
            return bits && bits <= 64 && component_bits(machine, bits);
        }

        bool supports_function(const compilation_context& context, symbol_id id, const target& machine, bool native, bool exported = false) {
            const auto& function = std::get<function_symbol>(context[id].value);
            if (context.function_syntax(id).contracts.constant_time &&
                (!native || machine.program_bits != 32 ||
                 (machine.architecture != "aarch64_native" && machine.architecture != "aarch64_linux" &&
                  machine.architecture != "aarch64_darwin" && machine.architecture != "aarch64_windows"))) return false;
            const auto boundary = exported || context.function_syntax(id).external();
            auto supports = [&](type_symbol type) {
                type = context.declarations.representation(type);
                if (!native) return supports_scalar(type, machine);
                if (boundary && register_type(type) == type_symbol::error) return false;
                const auto components = value_components(context, type);
                return !components.empty() && std::ranges::all_of(components, [&](type_symbol part) {
                    return component_bits(machine, scalar_width(part)) == scalar_width(part);
                });
            };
            if (function.variadic || function.c_variadic || (function.return_type != type_symbol::void_type && !supports(function.return_type))) return false;
            for (const auto param : context.runtime_parameters(id)) {
                const auto& parameter = std::get<parameter_symbol>(context[param].value);
                if (parameter.by_address() && is_struct_type(parameter.type)) {
                    // The ABI carries one address even when the record has multiple fields.
                    if (!native || !supports(usize_type) || value_components(context, parameter.type).empty()) return false;
                    continue;
                }
                if (parameter.borrow != borrow_kind::none && (!native || !has_native_scalar_layout(context.declarations.representation(parameter.type)))) return false;
                if (!supports(parameter.type)) return false;
            }
            return true;
        }

        class lowering {
            const compilation_context& context;
            const target& machine;
            const language_pack& language;
            program code;
            object_builder* object;
            bool allow_preferred;
            bool expanded_preferred = false;
            std::vector<unsigned> output_slots;

            struct activation {
                symbol_id function;
                std::map<std::size_t, frame_array> arrays;
                std::map<std::size_t, unsigned> objects;
                std::map<std::size_t, value_id> borrows;
            };
            std::vector<activation> calls;

            using locals = std::map<std::size_t, integer>;

            [[noreturn]] void unsupported() const {
                throw std::invalid_argument(language(msg::machine_unsupported, context[calls.back().function].name));
            }

            unsigned storage_width(type_symbol type) const {
                type = context.declarations.representation(type);
                return scalar_width(object ? register_type(type) : type);
            }

            std::vector<unsigned> widths(type_symbol type) const {
                if (type == type_symbol::void_type) return {};
                if (!object) return { storage_width(type) };
                std::vector<unsigned> result;
                for (const auto part : value_components(context, type)) result.push_back(scalar_width(part));
                if (result.empty()) unsupported();
                return result;
            }

            value_id action(std::string_view member, unsigned bits, std::vector<value_id> inputs, std::vector<unsigned> immediates = {}) {
                if (!object || !bits || component_bits(machine, bits) != bits) unsupported();
                const auto id = code.create({ bits });
                code.schedule(register_action{ member, id, std::move(inputs), std::move(immediates) });
                return id;
            }

            integer literal(std::uint64_t bits, unsigned width) {
                if (!width || width > 64 || !component_bits(machine, width)) unsupported();
                integer result;
                const auto bits_per_component = component_bits(machine, width);
                const auto mask = UINT64_MAX >> (64 - bits_per_component);
                for (unsigned shift = 0; shift < width; shift += bits_per_component) {
                    result.push_back(code.create({ bits_per_component, (bits >> shift) & mask }));
                }
                return result;
            }

            // Narrow native values stay sign- or zero-extended in a register.
            // Truncation is observable before a comparison, shift or subsequent cast.
            integer normalize(integer input, type_symbol type) {
                if (!object) return input;
                type = context.declarations.representation(type);
                const auto bits = type == type_symbol::boolean ? 1u : integer_width(type);
                if (!bits || bits >= 32) return input;
                const bool sign = is_integer(type) && !is_unsigned_integer(type);
                return { action("extend_integer", 32, { scalar(input) }, { bits, sign }) };
            }

            integer convert(integer input, type_symbol from, type_symbol to) {
                from = context.declarations.representation(from);
                to = context.declarations.representation(to);
                if (from == to || (is_text(from) && is_string_view(to))) return input;
                const auto width = storage_width(to);
                if (!width || input.empty()) unsupported();
                if (is_floating(from)) unsupported();
                if (to == type_symbol::real && is_integer(from)) {
                    if (input.size() != 1 || component_bits(machine, width) != width) unsupported();
                    const auto result = code.create({ width });
                    code.steps.emplace_back(operation{ "to_floating", result, input.front(), {}, from, to });
                    return { result };
                }
                if (storage_width(from) == width) return normalize(std::move(input), to);
                const auto bits = component_bits(machine, width);
                if (bits != code.values[input.front()].bits) {
                    if (input.size() != 1 || bits != width) unsupported();
                    const auto result = code.create({ bits });
                    code.values[result].producer = code.steps.size();
                    code.steps.emplace_back(operation{ "convert", result, input.front(), {}, from, to });
                    return normalize({ result }, to);
                }

                // All components have the same width. Truncation drops high
                // components and widening repeats a zero or sign component.
                const auto count = width / bits;
                if (count <= input.size()) {
                    input.resize(count);
                    return input;
                }
                value_id fill;
                if (is_unsigned_integer(from)) {
                    fill = code.create({ bits, 0 });
                } else {
                    const auto signed_component = integer_type(bits);
                    const auto distance = code.create({ bits, bits - 1 });
                    fill = binary({ token_kind::shift_right, signed_component, signed_component }, { input.back() }, { distance }).front();
                }
                input.resize(count, fill);
                return input;
            }

            integer fixed_product(type_symbol type, const integer& left, const integer& right) {
                const auto bits = storage_width(type);
                const auto word = integer_type(bits, true);
                const auto zero = literal(0, bits);
                const auto one = literal(1, bits);
                auto result = zero;
                for (unsigned i = 0; i < integer_width(type); ++i) {
                    const auto count = literal(i, bits);
                    const auto shifted = binary({ token_kind::shift_right, word, word, word }, right, count);
                    const auto bit = binary({ token_kind::ampersand, word, word }, shifted, one);
                    const auto mask = binary({ token_kind::minus, word, word }, zero, bit);
                    const auto term = binary({ token_kind::shift_left, word, word, word }, left, count);
                    const auto part = binary({ token_kind::ampersand, word, word }, term, mask);
                    result = binary({ token_kind::plus, word, word }, result, part);
                }
                return normalize(std::move(result), type);
            }

            integer binary(const bound_operator& op, const integer& left, const integer& right) {
                if (op.operation == token_kind::star && code.constant_time)
                    return fixed_product(op.operand_type, left, right);
                if (code.constant_time && (op.operation == token_kind::slash || op.operation == token_kind::percent)) {
                    const auto type = op.operand_type;
                    const auto bits = storage_width(type);
                    const auto word = integer_type(bits, true);
                    auto constant = [&](unsigned value) { return literal(value, bits); };
                    auto emit = [&](token_kind kind, const integer& a, const integer& b) {
                        if (kind == token_kind::greater_equals) {
                            auto bit = binary({ kind, word, type_symbol::boolean }, a, b);
                            return convert(std::move(bit), type_symbol::boolean, word);
                        }
                        return binary({ kind, word, word, word }, a, b);
                    };
                    auto result = codegen::fixed_division(op, normalize(left, type), normalize(right, type), constant, emit);
                    return normalize(std::move(result), type);
                }
                const auto* hook = std::ranges::find(binary_hooks, op.operation, &binary_hook::operation);
                if (hook == std::end(binary_hooks)) unsupported();
                const bool floating = op.operand_type == type_symbol::real;
                auto low = floating ? hook->floating : hook->integer;
                const auto high = floating ? std::string_view{} : hook->upper;
                if (op.operation == token_kind::shift_right && is_unsigned_integer(op.operand_type)) low = "shift_right_logical";
                if (low.empty() || left.size() != right.size() || (left.size() > 1 && high.empty())) unsupported();
                const bool carry_chain = left.size() > 1 && low != high;
                // Keep the carry chain contiguous, even if either operand is
                // itself the result of a multi-lane expression.
                integer result;
                for (std::size_t i = 0; i < left.size(); ++i) {
                    const auto bits = code.values[left[i]].bits;
                    if (code.values[right[i]].bits != bits) unsupported();
                    const auto id = code.create({ op.result_type == type_symbol::boolean ? 32u : bits });
                    code.values[id].producer = code.steps.size();
                    code.steps.emplace_back(operation{ i ? high : low, id, left[i], right[i], op.operand_type, op.result_type, op.shift_count_type, carry_chain });
                    result.push_back(id);
                }
                if (is_integer(op.result_type)) return normalize(std::move(result), op.result_type);
                return result;
            }

            integer right_operand(const function_body& file, locals& bindings, const bound_operator& op, node_id node) {
                if (op.operation == token_kind::shift_left || op.operation == token_kind::shift_right) {
                    const auto* count = file.expression_for(node);
                    if (!std::holds_alternative<std::monostate>(count->constant)) {
                        const auto width = integer_width(op.operand_type);
                        return literal(bits_of(count->converted_constant()) % width, storage_width(op.operand_type));
                    }
                    auto distance = convert(expression(file, bindings, node), count->converted_type(), op.operand_type);
                    const auto width = integer_width(op.operand_type);
                    if (object && width < 32) return binary({ token_kind::ampersand, type_symbol::integer, type_symbol::integer }, distance, literal(width - 1, 32));
                    return distance;
                }
                return expression(file, bindings, node);
            }

            value_id address_of_symbol(std::string name, bool external = false) {
                const auto id = code.create({ storage_width(usize_type) });
                code.schedule(symbol_address{ id, std::move(name), external });
                return id;
            }

            value_id frame_address(unsigned first) {
                return action("frame_address", storage_width(usize_type), {}, { first });
            }

            bool in_memory(symbol_id id) const {
                const auto& current = calls.back();
                const auto* variable = std::get_if<variable_symbol>(&context[id].value);
                return (variable && variable->borrowed_field) || current.objects.contains(id.index) ||
                    current.borrows.contains(id.index) || (object && object->global(id));
            }

            value_id location(symbol_id id) {
                const auto& current = calls.back();
                if (const auto it = current.borrows.find(id.index); it != current.borrows.end()) return it->second;
                if (const auto it = current.objects.find(id.index); it != current.objects.end()) return frame_address(it->second);
                // A projected alias has no independent register to save on a
                // control-flow edge. Recompute its fixed offset from the owner.
                if (const auto* variable = std::get_if<variable_symbol>(&context[id].value); variable && variable->borrowed_field) {
                    const auto& file = context.files[id.file_index];
                    const auto node = *variable->borrowed_field;
                    const auto& field = *file.expression_for(node)->operation;
                    const auto offset = context.declarations.layout_of(field.operand_type).offsets.at(field.field_index);
                    return byte_offset(location(*file.symbol_for(node)), offset);
                }
                if (object) {
                    if (const auto* global = object->global(id)) return address_of_symbol(global->name);
                }
                unsupported();
            }

            unsigned memory_bits(type_symbol type) const {
                type = context.declarations.representation(type);
                if (type == type_symbol::boolean) return 8;
                if (is_enum_type(type)) return 32;
                if (!has_native_scalar_layout(type)) unsupported();
                return static_cast<unsigned>(stride(type) * 8);
            }

            value_id byte_offset(value_id base, std::size_t offset) {
                if (!offset) return base;
                return scalar(binary({ token_kind::plus, usize_type, usize_type }, { base }, literal(offset, storage_width(usize_type))));
            }

            std::size_t field_width(type_symbol type) const {
                return is_struct_type(type) ? value_components(context, type).size() : 1;
            }

            integer field_value(const integer& value, type_symbol type, std::size_t index) const {
                const auto& fields = context.declarations.native_definition(type).fields;
                std::size_t first = 0;
                for (std::size_t i = 0; i < index; ++i) first += field_width(fields.at(i).second);
                const auto end = first + field_width(fields.at(index).second);
                if (end > value.size()) unsupported();
                return integer(value.begin() + first, value.begin() + end);
            }

            integer load(value_id address, type_symbol type) {
                type = context.declarations.representation(type);
                if (is_struct_type(type)) {
                    const auto& fields = context.declarations.native_definition(type).fields;
                    const auto layout = context.declarations.layout_of(type);
                    integer value;
                    for (std::size_t i = 0; i < fields.size(); ++i) {
                        const auto field = load(byte_offset(address, layout.offsets.at(i)), fields[i].second);
                        value.insert(value.end(), field.begin(), field.end());
                    }
                    return value;
                }
                const bool sign = is_integer(type) && !is_unsigned_integer(type);
                return { action("memory_load", storage_width(type), { address }, { memory_bits(type), sign }) };
            }

            void store(value_id address, const integer& value, type_symbol type) {
                if (is_struct_type(type)) {
                    const auto& fields = context.declarations.native_definition(type).fields;
                    const auto layout = context.declarations.layout_of(type);
                    std::size_t first = 0;
                    for (std::size_t i = 0; i < fields.size(); ++i) {
                        const auto end = first + field_width(fields[i].second);
                        if (end > value.size()) unsupported();
                        store(byte_offset(address, layout.offsets.at(i)), integer(value.begin() + first, value.begin() + end), fields[i].second);
                        first = end;
                    }
                    if (first != value.size()) unsupported();
                    return;
                }
                code.schedule(register_action{ "memory_store", {}, { address, scalar(value) }, { memory_bits(type) } });
            }

            integer read(const locals& bindings, symbol_id id, type_symbol type) {
                if (in_memory(id)) return load(location(id), type);
                const auto it = bindings.find(id.index);
                if (it == bindings.end()) unsupported();
                return it->second;
            }

            void write(locals& bindings, symbol_id id, integer value, type_symbol type) {
                if (in_memory(id)) store(location(id), value, type);
                else bindings[id.index] = std::move(value);
            }

            value_id offset_address(value_id base, type_symbol element, integer index, type_symbol index_type, token_kind operation = token_kind::plus) {
                const auto size = context.declarations.layout_of(element).size;
                if (!size) unsupported();
                auto offset = convert(std::move(index), index_type, usize_type);
                if (size > 1) {
                    const bool shift = std::has_single_bit(size);
                    offset = binary({ shift ? token_kind::shift_left : token_kind::star, usize_type, usize_type },
                                    offset, literal(shift ? std::countr_zero(size) : size, storage_width(usize_type)));
                }
                return scalar(binary({ operation, usize_type, usize_type }, { base }, offset));
            }

            void check_span_bounds(token_kind invalid, value_id position, value_id limit) {
                const auto test = scalar(binary({ invalid, usize_type, type_symbol::boolean }, { position }, { limit }));
                const label success{ code.labels++ };
                code.schedule(branch{ success, test });
                code.schedule(register_action{ "trap" });
                code.schedule(success);
            }

            value_id address(const function_body& file, locals& bindings, node_id node) {
                if (!object) unsupported();
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return address(file, bindings, group->expression);
                const auto& op = file.expression_for(node)->operation;
                if (op && op->operation == token_kind::dot) {
                    const bool indirect = is_struct_pointer(op->operand_type);
                    const auto record = indirect ? pointee(op->operand_type) : op->operand_type;
                    if (!is_struct_type(record)) unsupported();
                    value_id base;
                    if (const auto* member = std::get_if<unary_expression>(&syntax))
                        base = indirect ? scalar(expression(file, bindings, member->operand)) : address(file, bindings, member->operand);
                    else {
                        const auto id = file.symbol_for(node).value();
                        base = indirect ? scalar(read(bindings, id, op->operand_type)) : location(id);
                    }
                    return byte_offset(base, context.declarations.layout_of(record).offsets.at(op->field_index));
                }
                if (const auto* unary = std::get_if<unary_expression>(&syntax); unary && unary->operation == token_kind::star) {
                    return scalar(expression(file, bindings, unary->operand));
                }
                if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    const auto base_type = file.expression_for(item->array)->type;
                    value_id base;
                    if (is_fixed_array(base_type)) base = address(file, bindings, item->array);
                    else if (is_pointer(base_type)) base = scalar(expression(file, bindings, item->array));
                    else if (context.declarations.span_pointer(base_type) != type_symbol::error) {
                        const auto span = expression(file, bindings, item->array);
                        const auto index = expression(file, bindings, item->index);
                        check_span_bounds(token_kind::greater_equals, scalar(index), span.at(1));
                        return offset_address(span.front(), file.expression_for(node)->type, index, usize_type);
                    }
                    else if (is_text(base_type)) base = expression(file, bindings, item->array).front();
                    else unsupported();
                    auto index = expression(file, bindings, item->index);
                    return offset_address(base, file.expression_for(node)->type, std::move(index), file.expression_for(item->index)->converted_type());
                }
                if (std::holds_alternative<name_expression>(syntax)) return location(*file.symbol_for(node));
                unsupported();
            }

            integer constant(const constant_value& value, type_symbol type) {
                type = context.declarations.representation(type);
                if (const auto* text = std::get_if<constant_string>(&value)) {
                    if (object && is_pointer(type)) {
                        const auto unit = stride(pointee(type));
                        const auto& data = object->text((*text)->substr(0, (*text)->size() - unit), unit);
                        return { address_of_symbol(data.name) };
                    }
                    if (!object || !is_text(type)) unsupported();
                    const auto& data = object->text(**text, stride(text_unit(type)));
                    return { address_of_symbol(data.name), scalar(literal((*text)->size(), storage_width(usize_type))) };
                }
                if (const auto* pointer = std::get_if<static_address>(&value)) {
                    if (!object) unsupported();
                    if (!pointer->file) return literal(0, storage_width(usize_type));
                    if (is_function_pointer(type)) return { function_address({ *pointer->file, pointer->symbol }, type) };
                    const auto* data = object->global({ *pointer->file, pointer->symbol });
                    if (!data) unsupported();
                    return { address_of_symbol(data->name) };
                }
                if (const auto* record = std::get_if<constant_array>(&value)) {
                    if (!object || !is_struct_type(type)) unsupported();
                    const auto& fields = context.declarations.native_definition(type).fields;
                    if (fields.size() != (*record)->elements.size()) unsupported();
                    integer result;
                    for (std::size_t i = 0; i < fields.size(); ++i) {
                        const auto field = constant((*record)->elements[i], fields[i].second);
                        result.insert(result.end(), field.begin(), field.end());
                    }
                    return result;
                }
                if (!is_integer(type) && !is_enum_type(type) && type != type_symbol::boolean && type != type_symbol::real) unsupported();
                return literal(bits_of(value), storage_width(type));
            }

            void initialize_array(const function_body& file, locals& bindings, unsigned first, type_symbol type, node_id node) {
                const auto element = fixed_element(type);
                const auto count = fixed_length(type);
                const auto& syntax = file.syntax.tree[node].value;
                const auto* list = std::get_if<array_expression>(&syntax);
                const auto* folded = std::get_if<constant_array>(&file.expression_for(node)->constant);
                if (!list && !folded) unsupported();
                const auto length = list ? list->elements.size() : (*folded)->elements.size();
                if (length > count) unsupported();
                const auto slots = object_slots(type);
                if (length < count) code.schedule(register_action{ "zero_slots", {}, {}, { first, slots } });
                for (std::size_t i = 0; i < length; ++i) {
                    auto item = list ? expression(file, bindings, list->elements[i]) : constant((*folded)->elements[i], element);
                    const auto ptr = offset_address(frame_address(first), element, literal(i, storage_width(usize_type)), usize_type);
                    store(ptr, item, element);
                }
            }

            integer emit_instruction(const function_body& file, locals& bindings, const instruction_call& call) {
                const auto id = call.form.function;
                const auto& ins = context.instruction_syntax(call.form);
                const auto* registers = std::get_if<register_file>(&machine.storage);
                if (!registers || !machine.effects.contains({ id.file_index, id.index })) {
                    throw std::invalid_argument(language(msg::machine_instruction_target, ins.id.text));
                }
                selected_instruction selected{ id, ins.id.text, {}, true };
                integer result;
                std::vector<std::pair<symbol_id, value_id>> writes;
                for (std::size_t i = 0; i < ins.operands.size(); ++i) {
                    const auto& param = ins.operands[i];
                    const auto node = call.arguments[i];
                    auto& arg = selected.arguments.emplace_back();
                    if (param.direction == access::temporary) continue;
                    if (const auto bits = width(param.type.text)) {
                        const auto converted = resize_integer(file.expression_for(*node)->converted_constant(), integer_type(bits, true));
                        if (std::holds_alternative<std::monostate>(converted)) throw std::invalid_argument(language(msg::machine_immediate, param.id.text));
                        arg.immediate = bits_of(converted);
                        continue;
                    }
                    const auto bits = registers->widths.at(param.type.text);
                    if (!registers->banks.contains(bits)) throw std::invalid_argument(language(msg::machine_register_choices, param.type.text));
                    if (param.direction != access::output) {
                        const auto input = expression(file, bindings, *node);
                        if (input.size() != 1 || code.values[input.front()].bits != bits) unsupported();
                        arg.input = input.front();
                    }
                    if (param.direction == access::input) continue;
                    arg.output = code.create({ bits });
                    if (i == call.result) result.push_back(*arg.output);
                    else writes.emplace_back(file.symbol_for(*node).value(), *arg.output);
                }
                code.steps.emplace_back(std::move(selected));
                // All inputs observe the old values, including tied operands.
                for (const auto& [variable, value] : writes) write(bindings, variable, { value }, local_type(file, variable.index));
                return result;
            }

            integer expression(const function_body& file, locals& bindings, node_id node) {
                const auto* bound = file.expression_for(node);
                if (const auto it = file.source.instruction_calls.find(node.index); it != file.source.instruction_calls.end()) {
                    auto result = emit_instruction(file, bindings, it->second);
                    if (result.empty()) return result;
                    return convert(std::move(result), bound->type, bound->converted_type());
                }
                if (!bound) unsupported();
                if (bound->type == type_symbol::void_type) return expression_value(file, bindings, node, bound);
                if (object) {
                    if (value_components(context, bound->type).empty()) {
                        if (is_struct_type(bound->type))
                            throw std::invalid_argument(language(msg::machine_record_value, context.declarations.spelling(bound->type)));
                        unsupported();
                    }
                    if (bound->converted_type() != bound->type && value_components(context, bound->converted_type()).empty()) unsupported();
                } else if (!supports_scalar(context.declarations.representation(bound->converted_type()), machine) || !supports_scalar(context.declarations.representation(bound->type), machine)) {
                    unsupported();
                }
                if (!std::holds_alternative<std::monostate>(bound->constant)) return constant(bound->converted_constant(), bound->converted_type());
                return convert(expression_value(file, bindings, node, bound), bound->type, bound->converted_type());
            }

            frame_array array_storage(const function_body& file, locals& bindings, node_id node) {
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) return array_storage(file, bindings, group->expression);
                if (std::holds_alternative<name_expression>(syntax)) {
                    const auto id = file.symbol_for(node).value().index;
                    const auto& locals = calls.back().arrays;
                    if (const auto it = locals.find(id); it != locals.end()) return it->second;
                }

                const auto* bound = file.expression_for(node);
                const auto bits = storage_width(element_type(bound->type));
                const auto* registers = std::get_if<register_file>(&machine.storage);
                if (!registers || !bits || component_bits(machine, bits) != bits) unsupported();
                const auto* known = std::get_if<constant_array>(&bound->constant);
                const auto* literal_array = std::get_if<array_expression>(&syntax);
                if (!known && !literal_array) unsupported();
                const auto count = known ? (*known)->elements.size() : literal_array->elements.size();
                // Reserve the entire array first. An element may itself need stack
                // storage and may change the values read by the next element.
                const auto first = code.frame_slots;
                for (std::size_t i = 0; i < count; ++i) reserve(bits);
                const auto stride = registers->slot_count(bits);
                for (unsigned i = 0; i < count; ++i) {
                    const auto value = known ? literal(bits_of((*known)->elements[i]), bits) : expression(file, bindings, literal_array->elements[i]);
                    code.schedule(store_slot{ scalar(value), first + i * stride });
                }
                return { first, static_cast<unsigned>(count) };
            }

            integer combine(const bound_operator& op, const integer& left, const integer& right, type_symbol left_type) {
                if (is_function_pointer(op.operand_type))
                    return binary({ op.operation, usize_type, op.result_type }, left, right);
                if (!is_pointer(op.operand_type)) return binary(op, left, right);
                if (op.operation != token_kind::plus && op.operation != token_kind::minus) {
                    return binary({ op.operation, usize_type, op.result_type }, left, right);
                }
                const auto element = pointee(op.operand_type);
                if (op.result_type == isize_type) {
                    auto bytes = binary({ token_kind::minus, isize_type, isize_type }, left, right);
                    const auto size = context.declarations.layout_of(element).size;
                    if (!size) unsupported();
                    if (size == 1) return bytes;
                    return binary({ token_kind::slash, isize_type, isize_type }, bytes, literal(size, storage_width(isize_type)));
                }
                if (is_pointer(left_type)) return { offset_address(scalar(left), element, right, op.shift_count_type, op.operation) };
                return { offset_address(scalar(right), element, left, op.shift_count_type) };
            }

            integer short_circuit(const function_body& file, locals& bindings, const binary_expression& op, value_id left) {
                if (!std::holds_alternative<register_file>(machine.storage)) unsupported();
                const auto result = reserve(32);
                const label skip{ code.labels++ }, end{ code.labels++ };
                const bool either = op.operation == token_kind::double_pipe;
                const auto condition = either ? scalar(binary({ token_kind::hat, type_symbol::boolean, type_symbol::boolean }, { left }, literal(1, 32))) : left;
                code.schedule(branch{ skip, condition });

                auto taken = bindings;
                const auto right = scalar(expression(file, taken, op.right));
                code.schedule(store_slot{ right, result });
                // A definition on the right is visible only on the taken edge.
                std::map<std::size_t, unsigned> changed;
                for (const auto& [id, before] : bindings) {
                    if (taken.at(id) == before) continue;
                    const auto slot = reserve(code.values[scalar(before)].bits);
                    code.schedule(store_slot{ scalar(taken.at(id)), slot });
                    changed.emplace(id, slot);
                }
                code.schedule(branch{ end });
                code.schedule(skip);
                code.schedule(store_slot{ left, result });
                for (const auto& [id, slot] : changed) {
                    const auto previous = scalar(bindings.at(id));
                    code.schedule(store_slot{ previous, slot });
                    bindings[id] = { code.create({ code.values[previous].bits, {}, slot }) };
                }
                code.schedule(end);
                return { code.create({ 32, {}, result }) };
            }

            integer text_call(const function_body& file, locals& bindings, const call_expression& call, type_symbol result) {
                using enum instruction_kind;
                const auto receiver = call.arguments.front();
                const auto source = file.expression_for(receiver)->type;
                if (call.instruction == text_construct && is_fixed_array(source) && is_string_view(result)) {
                    const auto bytes = fixed_length(source) * stride(fixed_element(source));
                    return { address(file, bindings, receiver), scalar(literal(bytes, storage_width(usize_type))) };
                }
                if (!is_text(source)) unsupported();
                auto text = expression(file, bindings, receiver);
                if (text.size() != 2) unsupported();
                const auto bytes = text[1];
                const auto word = storage_width(usize_type);
                const auto unit = stride(text_unit(source));
                switch (call.instruction) {
                    case text_construct:
                        // Constructing an owner from a view would require a copy.
                        if (!is_string_view(result) && is_string_view(source)) unsupported();
                        return text;
                    case text_as_bytes:
                    case text_units: return text;
                    case text_empty: return binary({ token_kind::double_equals, usize_type, type_symbol::boolean }, { bytes }, literal(0, word));
                    case text_size:
                        if (unit != 1) return binary({ token_kind::shift_right, usize_type, usize_type }, { bytes }, literal(std::countr_zero(unit), word));
                        return { bytes };
                    case text_bytes: return { bytes };
                    default: unsupported();
                }
            }

            integer intrinsic(const function_body& file, locals& bindings, const call_expression& call) {
                using enum instruction_kind;
                if (call.instruction == native_syscall) {
                    if (!machine.members.contains(call.arguments.size() == 7 ? "syscall6" : "syscall3")) throw std::invalid_argument(language(msg::syscall_target));
                    system_call request;
                    for (auto arg : call.arguments) request.arguments.push_back(scalar(expression(file, bindings, arg)));
                    request.result = code.create({ storage_width(isize_type) });
                    code.schedule(request);
                    return { request.result };
                }
                if (call.instruction == fastfail) {
                    code.schedule(register_action{ "trap" });
                    return {};
                }
                if (call.instruction == assume) {
                    if (!ownership_assumption(file.syntax.tree.nodes, call.arguments.front()))
                        expression(file, bindings, call.arguments.front());
                    return {};
                }
                if (call.arguments.size() != 2) unsupported();
                const auto pointer = scalar(expression(file, bindings, call.arguments.front()));
                const auto value = scalar(expression(file, bindings, call.arguments.back()));
                const auto word = storage_width(usize_type);
                switch (call.instruction) {
                    case assume_bounds: return { pointer };
                    case readable: case writable: {
                        const auto empty = binary({ token_kind::double_equals, usize_type, type_symbol::boolean }, { value }, literal(0, word));
                        const auto present = binary({ token_kind::bang_equals, usize_type, type_symbol::boolean }, { pointer }, literal(0, word));
                        return binary({ token_kind::pipe, type_symbol::boolean, type_symbol::boolean }, empty, present);
                    }
                    case aligned: {
                        const auto mask = binary({ token_kind::minus, usize_type, usize_type }, { value }, literal(1, word));
                        const auto low = binary({ token_kind::ampersand, usize_type, usize_type }, { pointer }, mask);
                        return binary({ token_kind::double_equals, usize_type, type_symbol::boolean }, low, literal(0, word));
                    }
                    case exchange_acquire: return { action("atomic_exchange_acquire", 32, { pointer, value }) };
                    case store_release:
                        code.schedule(register_action{ "atomic_store_release", {}, { pointer, value } });
                        return {};
                    default: unsupported();
                }
            }

            integer expression_value(const function_body& file, locals& bindings, node_id node, const bound_expression* bound,
                                     std::span<const integer> inputs = {}) {
                const auto width = storage_width(bound->type);
                const auto& syntax = file.syntax.tree[node].value;
                if (std::holds_alternative<try_expression>(syntax)) throw std::invalid_argument(language(msg::exception_machine));
                if (const auto* selection = std::get_if<match_statement>(&syntax))
                    return match_value(file, bindings, *selection, bound->type);
                if (const auto it = file.source.function_addresses.find(node.index); it != file.source.function_addresses.end()) {
                    return { function_address(it->second, bound->type) };
                }
                if (std::holds_alternative<name_expression>(syntax)) {
                    const auto id = file.symbol_for(node);
                    if (!id) unsupported();
                    return read(bindings, *id, bound->type);
                }
                if (std::holds_alternative<null_expression>(syntax)) return literal(0, storage_width(usize_type));
                if (bound->operation && bound->operation->operation == token_kind::dot &&
                    (is_struct_pointer(bound->operation->operand_type) ||
                     (is_struct_type(bound->operation->operand_type) && std::holds_alternative<unary_expression>(syntax) &&
                      bound->category == value_category::lvalue)))
                    return load(address(file, bindings, node), bound->type);
                if (std::holds_alternative<qualified_name_expression>(syntax)) {
                    if (!bound->operation || !is_struct_type(bound->operation->operand_type)) unsupported();
                    const auto receiver = file.symbol_for(node);
                    if (!receiver) unsupported();
                    if (in_memory(*receiver)) return load(address(file, bindings, node), bound->type);
                    const auto type = bound->operation->operand_type;
                    return field_value(read(bindings, *receiver, type), type, bound->operation->field_index);
                }
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    return expression(file, bindings, group->expression);
                }
                if (const auto* subscript = std::get_if<subscript_expression>(&syntax)) {
                    const auto base = file.expression_for(subscript->array)->type;
                    if (native_memory(base) || is_text(base)) return load(address(file, bindings, node), bound->type);
                    const auto array = array_storage(file, bindings, subscript->array);
                    const auto index = scalar(expression(file, bindings, subscript->index));
                    const auto result = code.create({ width });
                    code.schedule(indexed_load{ array, index, result });
                    return { result };
                }
                if (const auto* op = std::get_if<binary_expression>(&syntax)) {
                    auto left = expression(file, bindings, op->left);
                    if (op->operation == token_kind::double_ampersand || op->operation == token_kind::double_pipe) {
                        return short_circuit(file, bindings, *op, scalar(left));
                    }
                    if (!bound->operation || is_text(bound->operation->operand_type)) unsupported();
                    const auto right = right_operand(file, bindings, *bound->operation, op->right);
                    return combine(*bound->operation, left, right, file.expression_for(op->left)->converted_type());
                }
                if (const auto* op = std::get_if<unary_expression>(&syntax)) {
                    if (op->operation == token_kind::dot && is_array_type(file.expression_for(op->operand)->type)) {
                        return literal(array_storage(file, bindings, op->operand).length, width);
                    }
                    if (op->operation == token_kind::ampersand) return { address(file, bindings, op->operand) };
                    auto operand = expression(file, bindings, op->operand);
                    switch (op->operation) {
                        case token_kind::star: return load(scalar(operand), bound->type);
                        case token_kind::dot:
                            if (is_struct_type(bound->operation->operand_type)) return field_value(operand, bound->operation->operand_type, bound->operation->field_index);
                            unsupported();
                        case token_kind::open_parenthesis: {
                            const auto from = bound->operation->operand_type;
                            return convert(std::move(operand), from == type_symbol::boolean ? integer_type(32, true) : from, bound->type);
                        }
                        case token_kind::plus: return operand;
                        case token_kind::bang: return binary({ token_kind::hat, type_symbol::boolean, type_symbol::boolean }, operand, literal(1, width));
                        case token_kind::minus:
                            if (bound->type == type_symbol::real) {
                                const auto payload = integer_type(width, true);
                                return binary({ token_kind::hat, payload, payload }, operand, literal(std::uint64_t{ 1 } << 63, width));
                            }
                            return binary({ token_kind::minus, bound->type, bound->type }, literal(0, width), operand);
                        case token_kind::tilde: return binary({ token_kind::hat, bound->type, bound->type }, operand, literal(UINT64_MAX, width));
                        default: unsupported();
                    }
                }
                if (const auto* assign = std::get_if<assignment_expression>(&syntax)) {
                    auto id = file.symbol_for(assign->target);
                    const auto* target = file.expression_for(assign->target);
                    if (target->operation && target->operation->operation == token_kind::dot) id.reset();
                    auto value = bound->operation ? right_operand(file, bindings, *bound->operation, assign->value)
                                                  : expression(file, bindings, assign->value);
                    std::optional<value_id> pointer;
                    if (!id) pointer = address(file, bindings, assign->target);
                    integer before;
                    if (bound->operation) {
                        before = id ? read(bindings, *id, target->type) : load(*pointer, target->type);
                        value = combine(*bound->operation, before, value, target->type);
                    }
                    if (id) write(bindings, *id, value, target->type);
                    else store(*pointer, value, target->type);
                    return assign->postfix ? before : value;
                }
                if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    if (const auto it = file.source.indirect_calls.find(node.index); it != file.source.indirect_calls.end())
                        return emit_indirect(file, bindings, *call, it->second);
                    const auto callee = file.symbol_for(node);
                    if (bound->distinct_construction) return expression(file, bindings, call->arguments.front());
                    if (object && call->instruction == instruction_kind::text_as_bytes) return text_call(file, bindings, *call, bound->type);
                    if (!callee && is_struct_type(bound->type)) {
                        if (call->instruction == instruction_kind::span_array) {
                            const auto array = call->arguments.front();
                            if (!is_fixed_array(file.expression_for(array)->type)) unsupported();
                            const auto count = fixed_length(file.expression_for(array)->type);
                            return { address(file, bindings, array), scalar(literal(count, storage_width(usize_type))) };
                        }
                        if (call->instruction == instruction_kind::span_subspan) {
                            const auto span = expression(file, bindings, call->arguments[0]);
                            const auto offset = expression(file, bindings, call->arguments[1]);
                            const auto count = scalar(expression(file, bindings, call->arguments[2]));
                            check_span_bounds(token_kind::greater, scalar(offset), span.at(1));
                            const auto remaining = binary({ token_kind::minus, usize_type, usize_type }, { span.at(1) }, offset);
                            check_span_bounds(token_kind::greater, count, scalar(remaining));
                            const auto element = pointee(context.declarations.span_pointer(bound->type));
                            return { offset_address(span.front(), element, offset, usize_type), count };
                        }
                        std::vector<integer> fields(call->arguments.size());
                        for (std::size_t step = 0; step < fields.size(); ++step) {
                            const auto i = call->parameter_at(step);
                            fields[i] = expression(file, bindings, call->arguments[i]);
                        }
                        integer result;
                        for (const auto& field : fields) result.insert(result.end(), field.begin(), field.end());
                        return result;
                    }
                    if (object && text_instruction(call->instruction)) return text_call(file, bindings, *call, bound->type);
                    if (object && call->instruction != instruction_kind::none && call->instruction != instruction_kind::fence) {
                        return intrinsic(file, bindings, *call);
                    }
                    if (call->instruction == instruction_kind::fence || (callee && context.is_fence_call(*callee))) {
                        if (!std::holds_alternative<register_file>(machine.storage)) unsupported();
                        const auto order = scalar(expression(file, bindings, call->arguments.front()));
                        code.schedule(thread_fence{ order });
                        return {};
                    }
                    if (!callee || !supports_function(context, *callee, machine, object != nullptr)) unsupported();
                    std::vector<integer> args(call->arguments.size());
                    const auto& declaration = context.function_syntax(*callee);
                    for (std::size_t step = 0; step < call->arguments.size(); ++step) {
                        const auto i = call->parameter_at(step);
                        const auto param = std::get<function_symbol>(context[*callee].value).parameters.at(i);
                        const auto& parameter = std::get<parameter_symbol>(context[param].value);
                        if (parameter.requires_constant) continue;
                        const auto argument = call->arguments[i];
                        if (const auto copy = file.syntax.tree.copied_argument(argument)) {
                            args[i] = inputs.empty() ? args[*copy] : inputs[*copy];
                            continue;
                        }
                        const bool evaluate = file.syntax.tree.default_call(*call, i) != nullptr;
                        if (parameter.by_address() && !evaluate && (!parameter.implicit_borrow || file.borrow_in_place(argument))) {
                            args[i] = { address(file, bindings, argument) };
                            continue;
                        }
                        args[i] = evaluate ? expression_value(file, bindings, argument, file.expression_for(argument), args)
                                           : expression(file, bindings, argument);
                        if (parameter.by_address()) {
                            const auto temporary = frame_address(reserve_object(parameter.type));
                            store(temporary, args[i], parameter.type);
                            args[i] = { temporary };
                        }
                    }
                    if (declaration.has_constant_parameters()) {
                        std::size_t next = 0;
                        for (std::size_t i = 0; i < args.size(); ++i) {
                            if (declaration.parameters[i].requires_constant) continue;
                            if (next != i) args[next] = std::move(args[i]);
                            ++next;
                        }
                        args.resize(next);
                    }
                    if (object) {
                        const bool preferred = declaration.inlining == inline_policy::preferred;
                        if ((preferred && (!allow_preferred || instruction_body(context, *callee))) || !object->inline_call(calls.back().function, *callee)) {
                            return emit_call(*callee, file.callee_index(node), args);
                        }
                        expanded_preferred |= preferred;
                    }
                    if (!declaration.body() || std::ranges::contains(calls, *callee, &activation::function)) unsupported();
                    return expand(*callee, file.callee_index(node), args);
                }
                unsupported();
            }

            std::vector<type_symbol> parameter_parts(symbol_id id) const {
                const auto& param = std::get<parameter_symbol>(context[id].value);
                if (param.by_address()) return { usize_type };
                return value_components(context, param.type);
            }

            argument_layout layout(symbol_id id) const {
                const encoder metadata(code, machine, language);
                const auto result = std::get<function_symbol>(context[id].value).return_type;
                // A large environment has no external ABI. The caller owns its
                // storage and passes the destination before the source parameters.
                const bool indirect = is_struct_type(result) && context.declarations.native_definition(result).closure_environment &&
                    widths(result).size() > metadata.property("argument_register_count", { 0 });
                std::vector<type_symbol> types;
                if (indirect) types.push_back(usize_type);
                for (const auto parameter : context.runtime_parameters(id)) {
                    const auto parts = parameter_parts(parameter);
                    types.insert(types.end(), parts.begin(), parts.end());
                }
                auto layout = classify_arguments(metadata, language, types);
                layout.indirect_result = indirect;
                // Platform-specific stack packing for sub-word parameters is
                // outside the scalar ABI. Never silently use the wrong offset.
                if (context.function_syntax(id).external() || id == object->pending.front().function) {
                    const auto limit = metadata.property("argument_register_count", { 0 });
                    std::size_t i = 0;
                    for (const auto param : context.runtime_parameters(id)) {
                        const auto& p = std::get<parameter_symbol>(context[param].value);
                        const auto& location = layout.locations.at(i++);
                        const auto type = context.declarations.representation(p.type);
                        const bool narrow = type == type_symbol::boolean || (is_integer(type) && integer_width(type) < 32);
                        if (!p.by_address() && narrow && location.position >= limit) {
                            throw std::invalid_argument(language(msg::machine_entry, context[id].name));
                        }
                    }
                }
                return layout;
            }

            argument_layout callback_layout(const function_signature& signature) const {
                const encoder metadata(code, machine, language);
                std::vector<type_symbol> types;
                for (const auto param : signature.parameters) {
                    const auto type = register_type(context.declarations.representation(param));
                    if (type == type_symbol::error) unsupported();
                    types.push_back(type);
                }
                auto result = classify_arguments(metadata, language, types);
                const auto limit = metadata.property("argument_register_count", { 0 });
                for (std::size_t i = 0; i < types.size(); ++i) {
                    const auto param = context.declarations.representation(signature.parameters[i]);
                    const bool narrow = param == type_symbol::boolean || (is_integer(param) && integer_width(param) < 32);
                    if (narrow && result.locations[i].position >= limit) unsupported();
                }
                return result;
            }

            value_id function_address(symbol_id id, type_symbol type) {
                if (!object || !supports_function(context, id, machine, true, true)) unsupported();
                callback_layout(context.declarations.signature(type));
                const bool external = context.function_syntax(id).external() != nullptr;
                return address_of_symbol(object->reference(id, 0), external);
            }

            value_id callback_address(const function_body& file, locals& bindings, const call_expression& call, const indirect_call& target) {
                if (target.binding) {
                    if (const auto* value = file.constant_argument(*target.binding)) return scalar(constant(*value, target.type));
                    return scalar(read(bindings, *target.binding, target.type));
                }
                const auto receiver = call.arguments.front();
                const auto value = expression(file, bindings, receiver);
                if (!target.field) return scalar(value);
                const auto type = file.expression_for(receiver)->type;
                if (is_struct_type(type)) return scalar(field_value(value, type, *target.field));
                if (!is_struct_pointer(type)) unsupported();
                const auto offset = context.declarations.layout_of(pointee(type)).offsets.at(*target.field);
                return scalar(load(byte_offset(scalar(value), offset), target.type));
            }

            integer emit_indirect(const function_body& file, locals& bindings, const call_expression& call, const indirect_call& target) {
                if (!object) unsupported();
                const auto address = callback_address(file, bindings, call, target);
                const auto& signature = context.declarations.signature(target.type);
                std::vector<integer> args;
                for (const auto arg : std::span(call.arguments).subspan(target.binding ? 0 : 1))
                    args.push_back(expression(file, bindings, arg));
                return emit_native_call(address, callback_layout(signature), signature.result, args);
            }

            integer emit_call(symbol_id id, std::size_t instance, const std::vector<integer>& args) {
                const auto type = std::get<function_symbol>(context[id].value).return_type;
                return emit_native_call(object->reference(id, instance), layout(id), type, args);
            }

            integer emit_native_call(call_target target, const argument_layout& placements, type_symbol type, const std::vector<integer>& args) {
                native_call call{ std::move(target), {}, {}, context.declarations.representation(type) == type_symbol::real };
                code.frame->outgoing_bytes = std::max(code.frame->outgoing_bytes, placements.stack_bytes);
                std::optional<unsigned> storage;
                if (placements.indirect_result) {
                    storage = reserve_object(type);
                    call.arguments.emplace_back(frame_address(*storage), placements.locations.front());
                }
                for (const auto& arg : args) {
                    for (const auto part : arg) {
                        const auto& location = placements.locations.at(call.arguments.size());
                        if (location.bits != code.values[part].bits) unsupported();
                        call.arguments.emplace_back(part, location);
                    }
                }
                if (call.arguments.size() != placements.locations.size()) unsupported();
                if (storage) {
                    code.schedule(std::move(call));
                    return load(frame_address(*storage), type);
                }
                for (const auto bits : widths(type)) call.results.push_back(code.create({ bits }));
                auto result = call.results;
                code.schedule(std::move(call));
                return normalize(std::move(result), type);
            }

            void emit_block(const function_body& file, locals& bindings, const basic_block& block) {
                for (const auto node : block.operations) {
                    if (const auto* expr = file.expression_for(node); expr && expr->evaluated_void) continue;
                    if (const auto* sequence = std::get_if<assembly_expression>(&file.syntax.tree[node].value)) {
                        code.schedule(native_sequence{ encode_instructions(code, machine, file.source.scope.file_index, *sequence) });
                        continue;
                    }
                    if (const auto* var = std::get_if<variable_declaration>(&file.syntax.tree[node].value)) {
                        const auto* initializer = file.expression_for(var->initializer);
                        const auto symbol = file.symbol_for(node).value();
                        const auto id = symbol.index;
                        const auto type = local_type(file, id);
                        if (std::get<variable_symbol>(context[symbol].value).borrowed_field) continue;
                        if (is_fixed_array(type)) {
                            if (!object) unsupported();
                            initialize_array(file, bindings, calls.back().objects.at(id), type, var->initializer);
                        } else if (is_array_type(initializer->type)) {
                            if (var->keyword != token_kind::val_keyword) unsupported();
                            // Fully folded arrays only need storage at a dynamic subscript.
                            if (std::holds_alternative<constant_array>(initializer->constant)) continue;
                            const auto storage = array_storage(file, bindings, var->initializer);
                            calls.back().arrays.emplace(id, storage);
                        } else {
                            write(bindings, symbol, expression(file, bindings, var->initializer), type);
                        }
                    } else {
                        expression(file, bindings, node);
                    }
                }
            }

            unsigned object_slots(type_symbol type) const {
                const auto slot_bits = std::get<register_file>(machine.storage).stack_bits;
                const auto element = is_fixed_array(type) ? fixed_element(type) : type;
                const auto count = is_fixed_array(type) ? fixed_length(type) : 1;
                const auto layout = context.declarations.layout_of(element);
                if (is_struct_type(element) && (layout.alignment > slot_bits / 8 || value_components(context, element).empty()))
                    throw std::invalid_argument(language(msg::machine_record_storage, context.declarations.spelling(type)));
                const auto bits = is_struct_type(element) ? layout.size * 8 : memory_bits(element);
                if (!bits || !count || count > 256 * slot_bits / bits) throw frame_limit(language);
                return static_cast<unsigned>((count * bits + slot_bits - 1) / slot_bits);
            }

            unsigned reserve_object(type_symbol type) {
                const auto first = code.frame_slots;
                code.frame_slots += object_slots(type);
                if (code.frame_slots > 256) throw frame_limit(language);
                return first;
            }

            void allocate_objects(const function_body& file, const control_flow_graph& graph, const function_access& access, locals& parameters) {
                auto& current = calls.back();
                auto allocate = [&](symbol_id id, type_symbol type) {
                    if (object->global(id) || current.borrows.contains(id.index)) return;
                    if (const auto* variable = std::get_if<variable_symbol>(&context[id].value); variable && variable->borrowed_field) return;
                    if (!is_fixed_array(type) && !access.addressed.contains(id.index)) return;
                    current.objects.emplace(id.index, reserve_object(type));
                };
                for (const auto id : context.runtime_parameters(current.function)) {
                    const auto& p = std::get<parameter_symbol>(context[id].value);
                    if (p.by_address()) {
                        current.borrows.emplace(id.index, scalar(parameters.at(id.index)));
                        parameters.erase(id.index);
                    } else if (access.addressed.contains(id.index)) {
                        allocate(id, p.type);
                        store(location(id), parameters.at(id.index), p.type);
                        parameters.erase(id.index);
                    }
                }
                for (const auto& block : graph.blocks) {
                    if (!block.reachable) continue;
                    for (const auto node : block.operations) {
                        if (!std::holds_alternative<variable_declaration>(file.syntax.tree[node].value)) continue;
                        const auto id = *file.symbol_for(node);
                        allocate(id, local_type(file, id.index));
                    }
                }
                // Locals introduced by match expressions are not CFG operations.
                for (auto index : access.addressed) {
                    if (current.objects.contains(index) || !std::holds_alternative<variable_symbol>(file.source.symbols[index].value)) continue;
                    allocate({ current.function.file_index, index }, local_type(file, index));
                }
            }

            unsigned reserve(unsigned bits) {
                if (!bits || component_bits(machine, bits) != bits) unsupported();
                const auto first = code.frame_slots;
                code.frame_slots += std::get<register_file>(machine.storage).slot_count(bits);
                if (code.frame_slots > 256) throw frame_limit(language);
                return first;
            }

            type_symbol local_type(const function_body& file, std::size_t index) const {
                const auto& symbol = file.source.symbols.at(index);
                if (const auto* param = std::get_if<parameter_symbol>(&symbol.value)) return param->type;
                return std::get<variable_symbol>(symbol.value).type.value();
            }

            value_id scalar(const integer& value) const {
                if (value.size() != 1) unsupported();
                return value.front();
            }

            using slots = std::vector<unsigned>;

            slots reserve_value(type_symbol type) {
                slots result;
                for (const auto bits : widths(type)) result.push_back(reserve(bits));
                return result;
            }

            integer reload(const slots& storage, type_symbol type) {
                integer result;
                for (const auto bits : widths(type)) result.push_back(code.create({ bits, {}, storage.at(result.size()) }));
                return result;
            }

            void save(const integer& value, const slots& storage, const integer* previous = nullptr, bool force = false) {
                if (value.size() != storage.size()) unsupported();
                for (std::size_t i = 0; i < value.size(); ++i) {
                    std::optional<value_id> old;
                    if (previous) old = previous->at(i);
                    if (value[i] != old || force) code.schedule(store_slot{ value[i], storage[i], old });
                }
            }

            integer match_value(const function_body& file, locals& bindings, const match_statement& selection, type_symbol type) {
                if (!std::holds_alternative<register_file>(machine.storage) || code.constant_time) unsupported();
                const label end{ code.labels++ };
                const auto result = reserve_value(type);
                auto path = bindings;
                auto bind = [&](node_id declaration) {
                    const auto& var = std::get<variable_declaration>(file.syntax.tree[declaration].value);
                    const auto id = file.symbol_for(declaration).value();
                    write(path, id, expression(file, path, var.initializer), local_type(file, id.index));
                };
                if (selection.subject) bind(*selection.subject);

                // A failed test or guard can modify an outer variable. All
                // incoming edges to the next label must agree on its location.
                std::map<std::size_t, slots> homes;
                for (const auto& [id, value] : bindings) {
                    const auto* var = std::get_if<variable_symbol>(&file.source.symbols[id].value);
                    if (var && var->read_only) continue;
                    homes.emplace(id, reserve_value(local_type(file, id)));
                }
                auto spill = [&] {
                    for (const auto& [id, storage] : homes) save(path.at(id), storage);
                };
                auto restore = [&] {
                    for (const auto& [id, storage] : homes) path[id] = reload(storage, local_type(file, id));
                };
                auto finish = [&](node_id body) {
                    save(expression(file, path, body), result);
                    spill();
                    code.schedule(branch{ end });
                };
                for (const auto& arm : selection.arms) {
                    const label miss{ code.labels++ };
                    if (!arm.tests.empty()) {
                        const label hit{ code.labels++ };
                        for (auto test : arm.tests) {
                            const bool last = test.index == arm.tests.back().index;
                            const label next = last ? miss : label{ code.labels++ };
                            const auto value = scalar(expression(file, path, test));
                            spill();
                            code.schedule(branch{ next, value });
                            code.schedule(branch{ hit });
                            if (!last) code.schedule(next);
                        }
                        code.schedule(hit);
                        restore();
                    }
                    for (auto field : arm.bindings) bind(field);
                    if (arm.guard) {
                        const auto test = scalar(expression(file, path, *arm.guard));
                        spill();
                        code.schedule(branch{ miss, test });
                    }
                    finish(arm.body);
                    code.schedule(miss);
                    restore();
                }
                if (selection.fallback) finish(*selection.fallback);
                else if (!selection.has_total_arm()) code.schedule(register_action{ "trap" });
                code.schedule(end);
                restore();
                for (auto& [id, value] : bindings) value = path.at(id);
                return reload(result, type);
            }

            integer emit_graph(const function_body& file, const control_flow_graph& graph, const locals& parameters, type_symbol result_type, const std::vector<block_liveness>& live) {
                if (!std::holds_alternative<register_file>(machine.storage)) unsupported();
                const auto result_slots = calls.size() == 1 ? output_slots : reserve_value(result_type);
                const auto first_label = code.labels;
                code.labels += graph.blocks.size();
                const label end{ code.labels++ };
                std::map<std::size_t, slots> homes;
                std::vector<std::size_t> order{ graph.entry.index };
                for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
                    if (!graph.blocks[i].reachable) continue;
                    if (i != graph.entry.index) order.push_back(i);
                    for (const auto variable : live[i].outgoing) {
                        if (homes.contains(variable) || in_memory({ calls.back().function.file_index, variable })) continue;
                        homes.emplace(variable, reserve_value(local_type(file, variable)));
                    }
                }
                auto target = [&](block_id id) { return label{ first_label + id.index }; };
                for (std::size_t position = 0; position < order.size(); ++position) {
                    const auto index = order[position];
                    const auto& block = graph.blocks[index];
                    const auto next = position + 1 < order.size() ? first_label + order[position + 1] : end.index;
                    code.schedule(label{ first_label + index });
                    locals bindings;
                    if (index == graph.entry.index) {
                        bindings = parameters;
                    } else {
                        for (const auto variable : live[index].incoming) {
                            if (in_memory({ calls.back().function.file_index, variable })) continue;
                            if (!homes.contains(variable)) unsupported();
                            bindings[variable] = reload(homes.at(variable), local_type(file, variable));
                        }
                    }
                    const auto incoming = bindings;
                    emit_block(file, bindings, block);
                    const auto& terminator = block.terminator;
                    const auto* condition = std::get_if<conditional_jump>(&terminator);
                    std::optional<value_id> test;
                    if (condition) test = scalar(expression(file, bindings, condition->condition));
                    for (const auto variable : live[index].outgoing) {
                        if (!homes.contains(variable)) continue;
                        const auto current = bindings.find(variable);
                        if (current == bindings.end()) unsupported();
                        const auto earlier = incoming.find(variable);
                        save(current->second, homes.at(variable), earlier == incoming.end() ? nullptr : &earlier->second, index == graph.entry.index);
                    }
                    label successor = end;
                    if (condition && file.source.constant_time_choices.contains(condition->condition.index)) {
                        const auto choice = file.source.constant_time_choices.at(condition->condition.index);
                        const auto yes = expression(file, bindings, choice.when_true);
                        const auto no = expression(file, bindings, choice.when_false);
                        const auto bits = storage_width(result_type);
                        const auto word = integer_type(bits, true);
                        const auto flag = convert({ *test }, integer_type(32, true), word);
                        const auto mask = binary({ token_kind::minus, word, word }, literal(0, bits), flag);
                        const auto delta = binary({ token_kind::hat, word, word }, yes, no);
                        const auto change = binary({ token_kind::ampersand, word, word }, delta, mask);
                        save(binary({ token_kind::hat, word, word }, no, change), result_slots);
                    } else if (condition) {
                        if (code.constant_time && !file.source.constant_time_loops.contains(condition->condition.index)) unsupported();
                        code.schedule(branch{ target(condition->if_false), test });
                        successor = target(condition->if_true);
                    } else if (const auto* edge = std::get_if<jump>(&terminator)) {
                        successor = target(edge->target);
                    } else if (const auto* exit = std::get_if<return_terminator>(&terminator)) {
                        const auto& statement = std::get<return_statement>(file.syntax.tree[exit->statement].value);
                        if (statement.expression) {
                            auto result = expression(file, bindings, *statement.expression);
                            save(result, result_slots);
                        }
                    } else if (const auto* stop = std::get_if<unreachable_terminator>(&terminator)) {
                        if (stop->trap) code.schedule(register_action{ "trap" });
                    } else if (!result_slots.empty()) {
                        unsupported();
                    }
                    if (successor.index != next) code.schedule(branch{ successor });
                }
                code.schedule(end);
                return reload(result_slots, result_type);
            }

            // Both alternatives must already be available. Evaluating an
            // unchosen call, subscript or arithmetic operation could have effects.
            std::optional<node_id> available_return(const function_body& file, const basic_block& block) const {
                if (!block.operations.empty()) return {};
                const auto* exit = std::get_if<return_terminator>(&block.terminator);
                if (!exit) return {};
                const auto value = std::get<return_statement>(file.syntax.tree[exit->statement].value).expression;
                if (!value) return {};
                const auto* bound = file.expression_for(*value);
                if (!std::holds_alternative<std::monostate>(bound->constant)) return value;
                if (bound->type != bound->converted_type()) return {};
                if (!std::holds_alternative<name_expression>(file.syntax.tree[*value].value)) return {};
                return value;
            }

            std::optional<integer> select_return(const function_body& file, const control_flow_graph& graph, locals& bindings, type_symbol type) {
                const auto bits = storage_width(type);
                if (!bits || !machine.hooks.contains("select") || component_bits(machine, bits) != bits) return {};
                const auto& start = graph.blocks[graph.entry.index];
                const auto* branch = std::get_if<conditional_jump>(&start.terminator);
                if (!branch) return {};
                const auto yes = available_return(file, graph.blocks[branch->if_true.index]);
                const auto no = available_return(file, graph.blocks[branch->if_false.index]);
                if (!yes || !no) return {};

                emit_block(file, bindings, start);
                const auto condition = scalar(expression(file, bindings, branch->condition));
                const auto left = scalar(expression(file, bindings, *yes));
                const auto right = scalar(expression(file, bindings, *no));
                const auto result = code.create({ bits });
                type = context.declarations.representation(type);
                code.steps.emplace_back(operation{ "select", result, left, right, type, type, type_symbol::error, false, condition });
                return integer{ result };
            }

            integer expand(symbol_id id, std::size_t instance, const std::vector<integer>& args) {
                calls.push_back({ id });
                const auto file = context.runtime_body(id, instance);
                const auto& function = std::get<function_symbol>(context[id].value);
                locals bindings;
                const auto parameters = context.runtime_parameters(id);
                for (std::size_t i = 0; i < args.size(); ++i) bindings.emplace(parameters[i].index, args[i]);

                const auto& graph = *file.flow_for(function.declaration);
                if (!function.is_noexcept() || std::ranges::any_of(graph.blocks, [](const auto& block) {
                        return block.reachable && (!block.handlers.empty() || std::holds_alternative<throw_terminator>(block.terminator));
                    })) throw std::invalid_argument(language(msg::exception_machine));
                const auto access = live_variables(context, file, graph);
                if (object) allocate_objects(file, graph, access, bindings);
                const bool branches = std::ranges::any_of(graph.blocks, [](const auto& block) {
                    return block.reachable && std::holds_alternative<conditional_jump>(block.terminator);
                });
                if (branches) {
                    std::optional<integer> selected;
                    if (!code.constant_time)
                        selected = select_return(file, graph, bindings, function.return_type);
                    auto result = selected ? std::move(*selected) : emit_graph(file, graph, bindings, function.return_type, access.blocks);
                    calls.pop_back();
                    return result;
                }
                auto current = graph.entry;
                for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
                    const auto& block = graph.blocks[current.index];
                    emit_block(file, bindings, block);
                    if (const auto* edge = std::get_if<jump>(&block.terminator)) {
                        current = edge->target;
                        continue;
                    }
                    const auto* exit = std::get_if<return_terminator>(&block.terminator);
                    if (!exit && function.return_type == type_symbol::void_type && std::holds_alternative<end_of_body>(block.terminator)) {
                        calls.pop_back();
                        return {};
                    }
                    if (!exit && object && std::holds_alternative<unreachable_terminator>(block.terminator)) {
                        if (std::get<unreachable_terminator>(block.terminator).trap) code.schedule(register_action{ "trap" });
                        integer ignored;
                        for (const auto bits : widths(function.return_type)) ignored.push_back(code.create({ bits, 0 }));
                        calls.pop_back();
                        return ignored;
                    }
                    if (!exit) unsupported();
                    const auto& statement = std::get<return_statement>(file.syntax.tree[exit->statement].value);
                    auto result = statement.expression ? expression(file, bindings, *statement.expression) : integer{};
                    calls.pop_back();
                    return result;
                }
                unsupported();
            }

        public:
            lowering(const compilation_context& context, const target& machine, const language_pack& language, cpu_feature_set features, object_builder* object = nullptr, bool allow_preferred = true) :
                context(context), machine(machine), language(language), code{ context, std::move(features) }, object(object), allow_preferred(allow_preferred) {}

            bool used_preferred_inline() const { return expanded_preferred; }
            std::vector<relocation> take_relocations() { return std::move(code.frame->relocations); }

            function_image emit_initializers() {
                const encoder metadata(code, machine, language);
                code.frame.emplace().call_relocation = metadata.property("call_relocation");
                for (const auto id : object->initializers) {
                    const function_body file(context.files[id.file_index]);
                    const auto& symbol = std::get<variable_symbol>(context[id].value);
                    const auto& declaration = std::get<variable_declaration>(file.syntax.tree[symbol.declaration].value);
                    calls.push_back({ id });
                    locals bindings;
                    const auto value = expression(file, bindings, declaration.initializer);
                    store(location(id), value, *symbol.type);
                    calls.pop_back();
                }
                auto bytes = allocate(code, machine, std::get<register_file>(machine.storage), language);
                return { ".jvav.init", std::move(bytes), take_relocations(), false, metadata.property("initializer_relocation") };
            }

            function_image emit_entry(const process_entry& plan) {
                const encoder metadata(code, machine, language);
                auto& frame = code.frame.emplace();
                frame.call_relocation = metadata.property("call_relocation");
                calls.push_back({ plan.body });
                if (plan.arguments) {
                    std::vector<integer> args;
                    for (const auto& location : layout(*plan.arguments).locations) {
                        auto slot = reserve(location.bits);
                        frame.parameters.emplace_back(slot, location);
                        args.push_back({code.create({location.bits, {}, slot})});
                    }
                    emit_call(*plan.arguments, 0, args);
                }
                code.output_slot = reserve(32);
                auto result = emit_call(plan.body, 0, {});
                for (auto cleanup : plan.cleanup) emit_call(cleanup, 0, {});
                code.output = plan.returns_void ? literal(0, 32) : std::move(result);
                for (auto id : code.output) ++code.values[id].uses;
                auto bytes = allocate(code, machine, std::get<register_file>(machine.storage), language);
                return { context.runtime_name(plan.body, 0), std::move(bytes), take_relocations() };
            }

            std::string emit(symbol_id entry, std::size_t instance = 0) {
                const auto& function = std::get<function_symbol>(context[entry].value);
                code.constant_time = context.function_syntax(entry).contracts.constant_time;
                if (const auto* body = instruction_body(context, entry)) {
                    if (code.constant_time) throw std::invalid_argument(language(msg::constant_time_control));
                    if (object) code.frame.emplace();
                    return encode_instructions(code, machine, entry.file_index, *body);
                }
                const auto* stack = std::get_if<stack_layout>(&machine.storage);
                const auto* registers = std::get_if<register_file>(&machine.storage);
                const auto parameters = context.runtime_parameters(entry);
                if (stack && parameters.size() > stack->locals) throw std::invalid_argument(language(msg::machine_locals));
                const auto result_bits = storage_width(function.return_type);
                if (stack && !result_bits) throw std::invalid_argument(language(msg::machine_entry, context[entry].name));
                std::vector<integer> args;
                std::optional<value_id> result_address;
                if (object) {
                    if (!registers) throw std::invalid_argument(language(msg::machine_entry, context[entry].name));
                    const encoder metadata(code, machine, language);
                    auto& frame = code.frame.emplace();
                    frame.call_relocation = metadata.property("call_relocation");
                    frame.floating = context.declarations.representation(function.return_type) == type_symbol::real;
                    const auto placements = layout(entry);
                    if (placements.indirect_result) {
                        const auto& location = placements.locations.front();
                        const auto slot = reserve(location.bits);
                        frame.parameters.emplace_back(slot, location);
                        result_address = code.create({ location.bits, {}, slot });
                    }
                    for (const auto param : parameters) {
                        integer arg;
                        for (const auto part : parameter_parts(param)) {
                            const auto& location = placements.locations.at(frame.parameters.size());
                            const auto slot = reserve(scalar_width(part));
                            frame.parameters.emplace_back(slot, location);
                            arg.push_back(code.create({ location.bits, {}, slot }));
                        }
                        const auto& symbol = std::get<parameter_symbol>(context[param].value);
                        if (!symbol.by_address()) arg = normalize(std::move(arg), symbol.type);
                        args.push_back(std::move(arg));
                    }
                    code.output_slot = code.frame_slots;
                    output_slots = reserve_value(function.return_type);
                    if (!result_address && output_slots.size() > 1 && output_slots.size() > metadata.property("argument_register_count", { 0 })) {
                        throw std::invalid_argument(language(msg::machine_entry, context[entry].name));
                    }
                } else {
                    for (const auto param : parameters) {
                        auto& arg = args.emplace_back();
                        const auto width = storage_width(std::get<parameter_symbol>(context[param].value).type);
                        const auto bits = component_bits(machine, width);
                        for (unsigned shift = 0; shift < width; shift += bits) {
                            arg.push_back(code.create({ bits, {}, code.output_slot }));
                            code.output_slot += stack ? 1 : registers->slot_count(bits);
                        }
                    }
                    code.frame_slots = code.output_slot;
                    if (registers && result_bits) {
                        const auto bits = registers->component_bits(result_bits);
                        output_slots.push_back(code.output_slot);
                        code.frame_slots += result_bits / bits * registers->slot_count(bits);
                    }
                }
                code.output = expand(entry, instance, args);
                if (result_address) {
                    store(*result_address, code.output, function.return_type);
                    code.output.clear();
                }
                for (const auto id : code.output) ++code.values[id].uses;
                if (stack) return emit_stack(code, machine, *stack, language);
                return allocate(code, machine, std::get<register_file>(machine.storage), language);
            }
        };
    }
}

namespace mamba {
    static std::string emit_target(const compilation_context& source, std::string_view architecture, std::string_view entry, std::span<const std::string_view> cpu_features, bool object, std::span<const std::string_view> sources = {}) {
        const auto lowered = detail::lower_closures(source);
        const auto& context = lowered ? *lowered : source;
        if (!object) context.require_portable_storage();
        const auto& language = context.files.at(0).syntax.language;
        if (context.has_dynamic_imports) throw std::invalid_argument(language(msg::dynamic_import_target));
        const auto found = context.machines.find(architecture);
        if (found == context.machines.end()) {
            for (const auto& file : context.files) {
                for (const auto& decl : file.syntax.machines.architectures) {
                    if (decl.id.text == architecture) throw std::invalid_argument(language(msg::machine_not_concrete, architecture));
                }
            }
            throw std::invalid_argument(language(msg::machine_unknown, architecture));
        }
        auto features = machine::resolve_features(context, architecture, cpu_features, language);
        const auto id = context.find_function(entry);
        if (id && object && architecture == "aarch64_darwin" && !sources.empty()) {
            if (auto program = lower_hosted_program(context, *id, sources))
                return assemble_bootstrap(context, *program);
        }
        if (!id || !context.function_syntax(*id).patterns.empty() || !context.function_syntax(*id).body() || !machine::supports_function(context, *id, found->second, object, true)) throw std::invalid_argument(language(msg::machine_entry, entry));
        if (context.function_syntax(*id).has_constant_parameters()) throw std::invalid_argument(language(msg::machine_entry, entry));
        if (context.function_syntax(*id).evaluation == evaluation_policy::immediate) throw std::invalid_argument(language(msg::constant_immediate_entry));
        const auto& target = found->second;
        if (!object) {
            for (const auto& file : context.files) {
                if (function_body(file).initializer()) throw std::invalid_argument(language(msg::machine_unsupported, entry));
            }
            return machine::lowering(context, target, language, std::move(features)).emit(*id);
        }

        machine::program program{ context, features };
        machine::encoder metadata(program, target, language);
        const auto format = metadata.property("object_format");
        if (format > static_cast<unsigned>(machine::object_format::coff)) throw std::invalid_argument(language(msg::machine_object_format));
        const auto machine_id = metadata.property("machine_id");
        machine::object_builder builder(context);
        if (!builder.define_globals()) throw std::invalid_argument(language(msg::machine_unsupported, entry));
        builder.reference(*id, 0);
        std::vector<machine::function_image> functions;
        if (auto plan = plan_process_entry(context, *id)) {
            builder.wrapped_body = plan->body;
            machine::lowering wrapper(context, target, language, features, &builder, false);
            functions.push_back(wrapper.emit_entry(*plan));
        }
        if (!builder.initializers.empty()) {
            // Initializers can themselves introduce reachable functions.
            machine::lowering startup(context, target, language, features, &builder, false);
            functions.push_back(startup.emit_initializers());
        }
        for (std::size_t i = 0; i < builder.pending.size(); ++i) {
            const auto [function, instance] = builder.pending[i];
            const auto first_reference = builder.pending.size();
            auto generate = [&](machine::lowering& generator) {
                auto bytes = generator.emit(function, instance);
                functions.push_back({ builder.reference(function, instance), std::move(bytes), generator.take_relocations(),
                                      i == 0 && !builder.wrapped_body });
            };
            machine::lowering generator(context, target, language, features, &builder);
            try {
                generate(generator);
            } catch (const machine::frame_limit&) {
                if (!generator.used_preferred_inline()) throw;
                // Retry only this function, retaining every required expansion.
                builder.discard_references_since(first_reference);
                machine::lowering retry(context, target, language, features, &builder, false);
                generate(retry);
            }
        }
        return machine::write_object(static_cast<machine::object_format>(format), machine_id, functions, builder.data, context.native_libraries);
    }

    std::string emit_machine(const compilation_context& context, std::string_view architecture, std::string_view entry, std::span<const std::string_view> cpu_features) {
        return emit_target(context, architecture, entry, cpu_features, false);
    }

    std::string emit_machine_object(const compilation_context& context, std::string_view architecture, std::string_view entry, std::span<const std::string_view> cpu_features, std::span<const std::string_view> sources) {
        return emit_target(context, architecture, entry, cpu_features, true, sources);
    }
}
