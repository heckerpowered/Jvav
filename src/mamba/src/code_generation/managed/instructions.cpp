#include <code_generation/managed/instructions.h>
#include <code_generation/source_error.h>
#include <messages.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <iterator>
#include <utility>

#include <boost/charconv/from_chars.hpp>

namespace mamba::managed::vm {
    using enum type_symbol;

    [[noreturn]] void environment::reject(const assembly_instruction& source, message_id<0> reason) const {
        reject(source, file.syntax.language(reason));
    }

    [[noreturn]] void environment::reject(const assembly_instruction& source, const std::string& reason) const {
        throw source_error(file.source.scope.file_index, source.span, file.syntax.language(msg::managed_instruction, source.mnemonic, reason));
    }

    value environment::representation(metadata_type type) const {
        if (type.reference()) return { kind::reference, type };
        if (type.scalar == metadata_type::primitive::native_integer) return { kind::native_integer };
        // CIL uses the same evaluation-stack category for R4 and R8.
        if (type.type == single && target == managed_target::jvm) return { kind::f32 };
        if (is_floating(type.type)) return { kind::f64 };
        return { integer_width(type.type) > 32 ? kind::i64 : kind::i32 };
    }

    void binder::arity(std::size_t count) const {
        if (args.size() != count) reject(msg::managed_operand);
    }

    std::int64_t binder::integer(std::string_view text, unsigned bits) const {
        const bool negative = text.starts_with('-');
        if (negative || text.starts_with('+')) text.remove_prefix(1);
        int radix = 10;
        if (text.starts_with("0x") || text.starts_with("0X")) radix = 16;
        else if (text.starts_with("0b") || text.starts_with("0B")) radix = 2;
        else if (text.starts_with("0o") || text.starts_with("0O")) radix = 8;
        if (radix != 10) text.remove_prefix(2);
        std::uint64_t magnitude = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, magnitude, radix);
        if (parsed.ec != std::errc{} || parsed.ptr != end) reject(msg::managed_operand);
        const auto sign = std::uint64_t{1} << (bits - 1);
        if (negative) {
            if (magnitude > sign) reject(msg::managed_operand);
            return static_cast<std::int64_t>(0 - magnitude);
        }
        // Non-decimal operands may spell the full bit pattern of a signed field.
        if (magnitude >= sign) {
            if (radix == 10 || magnitude - sign >= sign) reject(msg::managed_operand);
            return static_cast<std::int64_t>(magnitude - sign - sign);
        }
        return static_cast<std::int64_t>(magnitude);
    }

    std::uint64_t binder::floating(std::string_view text, unsigned bits) const {
        if (text.starts_with('+')) text.remove_prefix(1);
        const auto end = text.data() + text.size();
        auto parse = [&](auto& result) {
            const auto parsed = boost::charconv::from_chars_erange(text.data(), end, result);
            if (parsed.ec == std::errc::result_out_of_range && parsed.ptr == end && result == 0) return;
            if (parsed.ec != std::errc{} || parsed.ptr != end) reject(msg::managed_operand);
        };
        if (bits == 32) {
            float number;
            parse(number);
            return std::bit_cast<std::uint32_t>(number);
        }
        double number;
        parse(number);
        return std::bit_cast<std::uint64_t>(number);
    }

    std::size_t binder::literal(constant_value value) {
        env.body.constants.push_back(std::move(value));
        return env.body.constants.size() - 1;
    }

    constant_string binder::text(std::string_view spelling) const {
        const bool raw = spelling.starts_with("r\"");
        if (spelling.size() < (raw ? 3u : 2u) || (!raw && !spelling.starts_with('"')) || !spelling.ends_with('"')) reject(msg::managed_operand);
        for (std::size_t i = raw ? 2 : 1; i + 1 < spelling.size(); ++i) {
            if (spelling[i] == '"') reject(msg::managed_operand);
            if (!raw && spelling[i] == '\\' && ++i + 1 == spelling.size()) reject(msg::managed_operand);
        }
        token literal{ token_kind::string_literal, 0, spelling.size() };
        literal.has_escapes = spelling.contains('\\');
        std::string scratch;
        const auto decoded = literal.try_string_value(spelling, scratch);
        if (!decoded) reject(msg::managed_operand);
        return std::make_shared<const std::string>(*decoded);
    }

    metadata_type binder::type(std::string_view spelling) const {
        // In metadata, [] denotes a vector of managed elements. A native
        // fixed buffer T[N] has a different representation and no VM token.
        unsigned rank = 0;
        while (spelling.ends_with("[]")) {
            spelling.remove_suffix(2);
            if (++rank > 255) reject(msg::managed_operand);
        }
        if (spelling.contains('[') || spelling.contains(']')) reject(msg::managed_operand);
        metadata_type result;
        if (env.target == managed_target::dotnet && spelling == "System.Single") result = single;
        else if (env.target == managed_target::dotnet && spelling == "System.IntPtr") result.scalar = metadata_type::primitive::native_integer;
        else {
            bool ambiguous = false;
            const auto type = env.context.declarations.resolve(env.file.source.scope, spelling, ambiguous);
            if (ambiguous || (type != string && type != boolean && !is_floating(type) && !is_enum_type(type) &&
                (!is_integer(type) || integer_width(type) > 64))) reject(msg::managed_operand);
            result = type;
        }
        for (unsigned i = 0; i < rank; ++i) result = result.array();
        return result;
    }

    std::size_t binder::label(std::string_view spelling) const {
        const auto it = labels.find(spelling);
        if (it == labels.end()) reject(msg::instruction_label);
        return it->second;
    }

    void binder::branch(unsigned width, bool conditional) {
        arity(1);
        op.encoded.operand = branch_target{ label(args.front()), width, env.file.source.scope.file_index, &op.source };
        op.falls_through = conditional;
    }

    bool local_scopes::visible(const syntax_tree& tree, node_id declaration, std::size_t use) {
        const auto span = tree[declaration].span;
        if (span.offset + span.length > use) return false;
        if (!ends) {
            // Only a declaration directly in a block, for initializer or catch
            // binding can be followed by another statement in its scope. A
            // declaration used as an unbraced control body ends immediately.
            ends.emplace();
            auto remember = [&](node_id child, source_span owner) {
                if (std::holds_alternative<variable_declaration>(tree[child].value)) ends->emplace(child.index, owner.offset + owner.length);
            };
            for (const auto& node : tree.nodes) {
                if (const auto* block = std::get_if<block_statement>(&node.value)) {
                    for (const auto child : block->statements) remember(child, node.span);
                } else if (const auto* loop = std::get_if<for_statement>(&node.value)) {
                    remember(loop->initializer, node.span);
                } else if (const auto* attempt = std::get_if<try_expression>(&node.value)) {
                    for (const auto& arm : attempt->handlers) {
                        if (arm.binding) remember(*arm.binding, tree[arm.body].span);
                    }
                }
            }
        }
        const auto owner = ends->find(declaration.index);
        return owner != ends->end() && use < owner->second;
    }

    void binder::require_unrestricted_value(const symbol& item) const {
        if (!item.scalar) return;
        const auto& declared = env.context.declarations.scalars.at(*item.scalar);
        if (declared.kind == scalar_kind::range) env.reject(op.source, env.file.syntax.language(msg::unproven_range, declared.name));
    }

    void binder::require_writable(const symbol& item) const {
        const auto* parameter = std::get_if<parameter_symbol>(&item.value);
        const bool read_only = parameter
            ? parameter->borrow == borrow_kind::view || parameter->view_type || parameter->requires_constant
            : std::get<variable_symbol>(item.value).read_only;
        if (read_only) env.reject(op.source, env.file.syntax.language(msg::readonly_variable, item.name));
        // A writable address permits later indirect stores, so taking the
        // address requires the same permission as storing into the slot.
        require_unrestricted_value(item);
    }

    void binder::temporary(std::size_t slot, kind expected, slot_access access, std::int32_t increment) {
        // Keep both words of each long and double reserved for the same
        // variable on every path through this sequence.
        const auto [it, inserted] = temporary_types.try_emplace(slot, expected);
        if (it->second != expected) reject(msg::managed_slot);
        const auto end = slot + value{ expected }.words();
        if (inserted) {
            if (it != temporary_types.begin()) {
                const auto& [previous, type] = *std::prev(it);
                if (previous + value{ type }.words() > slot) reject(msg::managed_slot);
            }
            if (const auto next = std::next(it); next != temporary_types.end() && next->first < end) reject(msg::managed_slot);
        }
        op.temporary_type = expected;
        op.encoded.operand = local_access{ slot, access, increment, true };
        env.body.temporary_words = std::max(env.body.temporary_words, end);
    }

    std::optional<std::size_t> binder::named_slot() const {
        const auto& bindings = env.file.source.instruction_slots;
        const auto found = bindings.find({ env.sequence.index, op.source.span.offset });
        if (found == bindings.end() || found->second.file_index != env.file.source.scope.file_index) return {};
        return found->second.index;
    }

    type_symbol binder::local(std::string_view spelling, slot_space space, slot_access access, std::int32_t increment, std::optional<kind> expected) {
        const auto count = env.body.parameters.size();
        auto slot_type = [&](std::size_t slot) {
            return slot < count ? env.body.parameters[slot] : env.body.locals.at(slot - count);
        };
        std::optional<std::size_t> requested;
        if (!spelling.empty() && spelling.front() >= '0' && spelling.front() <= '9') {
            const auto index = integer(spelling, 32);
            const auto limit = op.description->operands.contains(":u8") ? UINT8_MAX : UINT16_MAX;
            if (index < 0 || index > limit) reject(msg::managed_slot);
            requested = static_cast<std::size_t>(index);
        }
        if (requested && space == slot_space::jvm) {
            // Raw JVM numbers denote physical slots, including the second
            // word of a long or double, which cannot itself be addressed.
            std::size_t physical = 0, logical = 0;
            while (physical < *requested && logical < count + env.body.locals.size()) {
                physical += env.representation(slot_type(logical++)).words();
            }
            if (physical > *requested) reject(msg::managed_slot);
            if (logical == count + env.body.locals.size()) {
                if (!expected || *requested + value{ *expected }.words() > UINT16_MAX) reject(msg::managed_slot);
                temporary(*requested - physical, *expected, access, increment);
                return void_type;
            }
            requested = logical;
        }
        if (requested && space == slot_space::locals) {
            if (*requested >= env.body.locals.size()) reject(msg::managed_slot);
            *requested += count;
        }

        // Only source variables are available. Hidden status parameters and
        // temporaries also occupy slots but never appear in this map.
        auto selected = env.slots.end();
        if (requested) {
            selected = std::ranges::find_if(env.slots, [&](const auto& entry) { return entry.second == *requested; });
        } else if (const auto index = named_slot()) {
            selected = env.slots.find(*index);
        }
        if (selected == env.slots.end()) reject(msg::managed_slot);
        const auto [index, slot] = *selected;
        if (space == slot_space::arguments && slot >= count) reject(msg::managed_slot);
        if (space == slot_space::locals && slot < count) reject(msg::managed_slot);
        const auto& item = env.file.source.symbols.at(index);
        // Named operands already went through lexical lookup. A numeric
        // operand must not reach outside the variable's scope either.
        if (requested) {
            const auto* variable = std::get_if<variable_symbol>(&item.value);
            if (variable && !env.scopes.visible(env.file.syntax.tree, variable->declaration, op.source.span.offset))
                reject(msg::managed_slot);
        }
        if (access != slot_access::load) require_writable(item);
        op.encoded.operand = local_access{ slot, access, increment };
        op.lowered.type = slot_type(slot);
        return op.lowered.type;
    }

    instruction binder::field(bool store) const {
        arity(1);
        const auto index = named_slot();
        if (!index || !env.globals.contains(*index)) reject(msg::managed_operand);
        const auto& symbol = env.file.source.symbols.at(*index);
        const auto& variable = std::get<variable_symbol>(symbol.value);
        if (store) require_writable(symbol);
        return { store ? opcode::store_static : opcode::load_static, *variable.type, env.globals.at(*index) };
    }

    instruction binder::call() {
        arity(1);
        bool ambiguous = false;
        const auto found = env.file.source.scope.lookup_function(env.context.functions, args.front(), ambiguous);
        if (found == env.context.functions.end() || ambiguous || !env.context.function_overloads(found->second).empty()) reject(msg::managed_operand);
        const auto id = found->second;
        const auto& syntax = env.context.function_syntax(id);
        const auto& signature = std::get<function_symbol>(env.context[id].value);
        // The Jvav exceptional convention needs a hidden status cell and
        // handler dispatch. It is not a single invokestatic/call operation.
        if (((name == "calli" || name == "jmp" || op.tail_call) && syntax.inlining == inline_policy::required) ||
            !signature.is_noexcept() || syntax.has_constant_parameters() || syntax.unsafe_call ||
            syntax.evaluation == evaluation_policy::immediate || !syntax.body()) reject(msg::managed_opcode);
        const auto method = env.functions.find(env.context.runtime_name(id, 0));
        if (method == env.functions.end()) reject(msg::managed_operand);
        // A token does not invoke a method. A stack call, including calli,
        // has no bound arguments with which to prove a source precondition.
        if (name == "ldtoken" || name == "ldftn") return { opcode::call, signature.return_type, method->second };
        auto check = [&](const std::vector<comparison_contract>& conditions) {
            for (const auto& condition : conditions) {
                if (condition.postcondition) continue;
                const auto requirement = describe_contract(env.context, id, condition);
                env.reject(op.source, env.file.syntax.language(msg::precondition_failed, args[0] + " (" + requirement + ")"));
            }
        };
        check(syntax.contracts.conditions);
        check(signature.inferred.conditions);
        if ((name == "jmp" || op.tail_call) && signature.return_type != env.body.result) reject(msg::managed_return);
        if (name == "jmp" && signature.parameters.size() != env.body.parameters.size()) reject(msg::managed_operand);
        for (const auto parameter : signature.parameters) {
            const auto type = std::get<parameter_symbol>(env.context[parameter].value).type;
            require_unrestricted_value(env.context[parameter]);
            if (name == "jmp" && type != env.body.parameters[op.parameters.size()]) reject(msg::managed_operand);
            op.parameters.push_back(env.representation(type));
        }
        return { opcode::call, signature.return_type, method->second };
    }

    void binder::finish() {
        arity(0);
        op.lowered = { opcode::ret, env.body.result };
        op.falls_through = false;
    }

    [[noreturn]] void verifier::mismatch() const { env.reject(op.source, msg::managed_stack); }

    value verifier::pop() {
        if (stack.values.empty()) mismatch();
        const auto result = stack.values.back();
        stack.values.pop_back();
        stack.height -= env.target == managed_target::jvm ? result.words() : 1;
        return result;
    }

    void verifier::pop(value expected) {
        const auto actual = pop();
        if (expected.category == kind::reference && actual.reference() &&
            (expected.type == void_type || actual.category == kind::null_reference)) return;
        if (actual != expected) mismatch();
    }

    void verifier::push(value item) {
        stack.values.push_back(item);
        stack.height += env.target == managed_target::jvm ? item.words() : 1;
        env.body.max_stack = std::max(env.body.max_stack, stack.height);
    }

    metadata_type verifier::array() {
        const auto item = pop();
        if (item.category != kind::reference || !has_array_storage(item.type.type)) mismatch();
        return item.type.element();
    }

    void verifier::temporary(const local_access& access) {
        if (access.access == slot_access::store) {
            const auto item = pop();
            if (item.category != *op.temporary_type && !(*op.temporary_type == kind::reference && item.reference())) mismatch();
            stack.initialized.insert_or_assign(access.slot, item);
            return;
        }
        const auto it = stack.initialized.find(access.slot);
        if (it == stack.initialized.end()) env.reject(op.source, msg::managed_slot);
        if (access.access == slot_access::load) push(it->second);
    }

    void verifier::apply() {
        const auto type = op.lowered.type;
        switch (op.lowered.op) {
            case opcode::label: return;
            case opcode::ret:
                if (type != void_type) pop(env.representation(type));
                if (!stack.values.empty()) env.reject(op.source, msg::managed_return);
                return;
            case opcode::new_array:
                pop(kind::i32);
                return push(env.representation(array_of(type)));
            case opcode::load_static: return push(env.representation(type));
            case opcode::store_static: return pop(env.representation(type));
            case opcode::call:
                for (auto it = op.parameters.rbegin(); it != op.parameters.rend(); ++it) pop(*it);
                if (type != void_type) push(env.representation(type));
                return;
            default: break;
        }
        if (const auto* access = std::get_if<local_access>(&op.encoded.operand)) {
            if (access->temporary) return temporary(*access);
            switch (access->access) {
                case slot_access::increment: return;
                case slot_access::load: return push(env.representation(type));
                case slot_access::store: return pop(env.representation(type));
                case slot_access::address: return push({ kind::address, type });
            }
        }
        if (env.target == managed_target::jvm) verify_jvm();
        else verify_cil();
    }

    namespace {
        bool valid_label(std::string_view name) {
            if (name.empty() || (name.front() >= '0' && name.front() <= '9')) return false;
            return std::ranges::all_of(name, [](unsigned char c) {
                return c == '_' || c >= 0x80 || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
            });
        }

        // A label gets a single entry state, including on loop back edges.
        // Null can join any specific reference. Other value kinds must agree.
        bool merge(const environment& env, const operation& op, stack_state& entry, const stack_state& incoming) {
            if (entry.values.size() != incoming.values.size()) env.reject(op.source, msg::managed_join);
            bool changed = false;
            for (std::size_t i = 0; i < entry.values.size(); ++i) {
                auto& previous = entry.values[i];
                const auto next = incoming.values[i];
                if (previous == next) continue;
                if (!previous.reference() || !next.reference()) env.reject(op.source, msg::managed_join);
                if (next.category == kind::null_reference) continue;
                if (previous.category != kind::null_reference) env.reject(op.source, msg::managed_join);
                previous = next;
                changed = true;
            }
            // A temporary is readable only when every incoming edge has
            // assigned it. A later explicit store can establish it again.
            for (auto it = entry.initialized.begin(); it != entry.initialized.end();) {
                const auto other = incoming.initialized.find(it->first);
                if (other == incoming.initialized.end()) {
                    it = entry.initialized.erase(it);
                    changed = true;
                    continue;
                }
                if (auto& previous = it->second; previous != other->second && other->second.category != kind::null_reference) {
                    if (previous.category != kind::null_reference) env.reject(op.source, msg::managed_join);
                    previous = other->second;
                    changed = true;
                }
                ++it;
            }
            return changed;
        }

        std::vector<bool> verify(const environment& env, const std::vector<operation>& code, const std::vector<std::size_t>& destinations, std::size_t first_label, bool terminates) {
            // Save states only at block entries. A long straight-line sequence
            // needs one mutable stack, not a copy after every push.
            std::vector<std::optional<stack_state>> entries(code.size());
            std::vector<bool> reachable(code.size());
            std::vector<std::size_t> work{ 0 };
            entries[0].emplace();
            auto enter = [&](std::size_t target, const stack_state& stack) {
                if (!entries[target]) entries[target] = stack;
                else if (!merge(env, code[target], *entries[target], stack)) return;
                work.push_back(target);
            };

            while (!work.empty()) {
                const auto start = work.back();
                work.pop_back();
                auto stack = *entries[start];
                auto jump = [&](std::size_t label) { enter(destinations.at(label - first_label), stack); };
                for (std::size_t i = start; i < code.size(); ++i) {
                    const auto& op = code[i];
                    if (i != start && op.lowered.op == opcode::label) {
                        enter(i, stack);
                        break;
                    }
                    reachable[i] = true;
                    verifier{ env, op, stack }.apply();
                    if (const auto* target = std::get_if<branch_target>(&op.encoded.operand)) jump(target->label);
                    if (const auto* table = std::get_if<branch_table>(&op.encoded.operand)) {
                        for (const auto label : table->labels) jump(label);
                    }
                    if (!op.falls_through) break;
                    if (i + 1 == code.size() && (terminates || !stack.values.empty())) env.reject(op.source, msg::managed_return);
                }
            }
            return reachable;
        }

        void emit_explicit(method& body, vm_instruction op) {
            body.code.push_back({ opcode::explicit_instruction, void_type, body.explicit_code.size() });
            body.explicit_code.push_back(std::move(op));
        }
    }

    void emit_sequence(const environment& env, const assembly_expression& sequence) {
        if (sequence.instructions.empty()) return;
        const auto target = env.target == managed_target::jvm ? instruction_set::jvm : instruction_set::msil;
        if (sequence.target != target) env.reject(sequence.instructions.front(), msg::managed_opcode);

        const auto first_label = env.body.labels;
        std::vector<std::size_t> destinations;
        std::unordered_map<std::string_view, std::size_t> labels;
        std::vector<operation> code;
        code.reserve(sequence.instructions.size());
        for (const auto& source : sequence.instructions) {
            if (source.mnemonic == "label") {
                if (source.operands.size() != 1 || !valid_label(source.operands.front())) env.reject(source, msg::instruction_label);
                if (!labels.emplace(source.operands.front(), env.body.labels).second) env.reject(source, msg::instruction_label);
                destinations.push_back(code.size());
                auto& mark = code.emplace_back(source);
                mark.lowered = { opcode::label, void_type, env.body.labels++ };
            } else {
                const auto* description = find_opcode(target, source.mnemonic);
                if (target == instruction_set::jvm && source.mnemonic == "wide") {
                    if (source.operands.empty()) env.reject(source, msg::managed_operand);
                    description = find_opcode(target, source.operands.front() + "_w");
                    if (!description || (description->kind != "LOAD" && description->kind != "STORE" &&
                        description->kind != "INCREMENT")) env.reject(source, msg::managed_opcode);
                }
                if (!description || description->opcode.empty()) env.reject(source, msg::managed_opcode);
                auto& ins = code.emplace_back(source, description);
                const auto bytes = description->opcode;
                const auto parsed = std::from_chars(bytes.data(), bytes.data() + bytes.size(), ins.encoded.encoding, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != bytes.data() + bytes.size()) env.reject(source, msg::managed_opcode);
            }
        }
        std::map<std::size_t, kind> temporary_types;
        if (target == instruction_set::msil) bind_prefixes(env, code);
        for (auto& op : code) {
            if (op.lowered.op == opcode::label) continue;
            binder bind{ env, labels, temporary_types, op };
            if (target == instruction_set::jvm) bind.bind_jvm();
            else bind.bind_cil();
        }

        const auto reachable = verify(env, code, destinations, first_label, sequence.terminates);
        for (std::size_t i = 0; i < code.size(); ++i) {
            if (!reachable[i]) continue;
            auto& op = code[i];
            if (op.lowered.op == opcode::explicit_instruction) emit_explicit(env.body, std::move(op.encoded));
            else env.body.code.push_back(op.lowered);
        }
    }

    void append_instruction(method& caller, const vm_instruction& source, std::size_t slots, std::size_t constants, std::size_t labels) {
        auto op = source;
        if (auto* access = std::get_if<local_access>(&op.operand)) access->slot += access->temporary ? caller.temporary_words : slots;
        if (auto* literal = std::get_if<pool_literal>(&op.operand)) literal->index += constants;
        if (auto* branch = std::get_if<branch_target>(&op.operand)) branch->label += labels;
        if (auto* table = std::get_if<branch_table>(&op.operand)) {
            for (auto& label : table->labels) label += labels;
        }
        emit_explicit(caller, std::move(op));
    }
} // namespace mamba::managed::vm
