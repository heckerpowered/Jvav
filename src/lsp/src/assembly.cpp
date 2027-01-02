#include <analysis.h>

#include <algorithm>

namespace jvav {
    using namespace mamba;

    namespace {
        constexpr instruction_set targets[] = {
            instruction_set::aarch64, instruction_set::x86_64, instruction_set::jvm, instruction_set::msil
        };

        bool imported(const namespace_scope& scope, instruction_set target) {
            const auto name = assembly_namespace(target);
            return scope.name == name || std::ranges::contains(scope.imports, name);
        }

        std::string_view platform(instruction_set target) {
            return short_name(assembly_namespace(target));
        }

        bool uses_label(const assembly_opcode& op, const assembly_instruction& instruction, std::size_t index) {
            if (branch_operand(op, index)) return true;
            if (index >= instruction.operands.size()) return false;
            if (op.target == instruction_set::x86_64) return instruction.operands[index].contains("[rip+");
            if (op.target != instruction_set::aarch64 || index + 1 != instruction.operands.size()) return false;
            return arm_label_operand(op.mnemonic) && names_local_label(op.target, instruction.operands[index]);
        }

        const instruction_reference* reference(const assembly_opcode& op) {
            auto name = op.name;
            if (op.mnemonic == "return" || op.mnemonic == "break" || op.mnemonic == "throw") name.remove_suffix(1);
            if (op.mnemonic.starts_with("b.")) name = "b_cond";
            if (op.mnemonic.starts_with("bc.")) name = "bc_cond";
            return find_instruction("__" + std::string(platform(op.target)) + "_" + std::string(name));
        }

        constexpr instruction_reference label{
            "label", "label(name)", "Defines a branch target within the current sequence of instruction statements.", "", true
        };
    } // namespace

    const instruction_reference analysis::register_of{
        register_operand_name, "register_of(name)",
        "Asks LLVM to choose a register for a local variable or a by-value parameter for this instruction. "
        "The register can differ from the one used to pass the argument.\n\n"
        "**Example** `mov(register_of(result), register_of(value))` copies `value` into `result`. "
        "The destination must be a writable local variable. Use matching 32-bit or 64-bit integers for integer instructions. "
        "Use matching floating-point operands for fsqrt, double for sqrtsd and float for sqrtss."
        " On AArch64, use variables for all operands in this form. A physical register such as `w1` cannot be mixed with `register_of`.",
        "", true
    };

    bool analysis::imports_native_instructions(const namespace_scope& scope) {
        return imported(scope, instruction_set::aarch64) || imported(scope, instruction_set::x86_64);
    }

    const assembly_opcode* analysis::visible_instruction(const namespace_scope& scope, std::string_view name) {
        const assembly_opcode* result = nullptr;
        for (const auto target : targets) {
            if (!imported(scope, target)) continue;
            const auto* op = find_instruction_name(target, name);
            if (!op) continue;
            if (result) return nullptr;
            result = op;
        }
        return result;
    }

    std::string analysis::assembly_signature(const assembly_opcode& op) {
        auto result = "instruction(" + std::string(platform(op.target)) + ") " + std::string(op.name);
        const auto* entry = reference(op);
        if (!entry || !entry->parameters[1].empty()) return result + "(...)";
        result += entry->parameters.front();
        return result;
    }

    json::value analysis::instruction_help(const assembly_opcode& op, std::size_t position) const {
        const auto* entry = reference(op);
        if (!entry || op.restriction) return nullptr;
        const auto prefix = "instruction(" + std::string(platform(op.target)) + ") " + std::string(op.name);
        const json::object docs{ { "kind", "markdown" }, { "value", instructions.description(op) } };
        json::array signatures;
        std::optional<std::size_t> selected;
        for (auto form : entry->parameters) {
            if (form.empty()) break;
            const auto label = prefix + std::string(form);
            form = form.substr(1, form.size() - 2);
            json::array params;
            while (!form.empty()) {
                const auto comma = form.find(',');
                params.push_back(json::object{ { "label", form.substr(0, comma) } });
                if (comma == form.npos) break;
                form.remove_prefix(comma + 1);
                while (form.starts_with(' ')) form.remove_prefix(1);
            }
            if (!selected && position < params.size()) selected = signatures.size();
            const auto active = params.empty() ? 0 : std::min(position, params.size() - 1);
            signatures.push_back(json::object{ { "label", label }, { "parameters", std::move(params) },
                                                { "activeParameter", active }, { "documentation", docs } });
        }
        if (signatures.empty()) return nullptr;
        const auto active = selected.value_or(0);
        const auto parameter = signatures[active].at("activeParameter");
        return json::object{ { "signatures", std::move(signatures) }, { "activeSignature", active }, { "activeParameter", parameter } };
    }

    std::string analysis::instruction_catalog::description(const assembly_opcode& op, bool include_encoding) const {
        const auto* entry = reference(op);
        auto result = "`" + std::string(assembly_namespace(op.target)) + "` · `" + std::string(op.mnemonic) + "`";
        if (entry) result += "\n\n" + reference_markdown(*entry, include_encoding);
        return result;
    }

    void analysis::index_assembly(std::size_t index, node_id node, const assembly_expression& sequence) const {
        auto& file = files[index];
        const auto& unit = context.files[index];
        const auto span = unit.syntax.tree[node].span;
        const std::string_view text = *file.text;
        std::map<std::string_view, source_span> labels;
        std::vector<source_span> operands;
        for (const auto& instruction : sequence.instructions) {
            const auto base = instruction.span.offset;
            const bool define = instruction.mnemonic == "label";
            const auto* op = find_opcode(sequence.target, instruction.mnemonic);
            if (define) file.names.push_back({ { base, label.label.size() }, instruction_use{ &label, type_symbol::void_type }, false });
            else if (op) file.names.push_back({ { base, op->name.size() }, op, false });

            std::optional<symbol_id> operand;
            if (const auto slot = unit.instruction_slots.find({ node.index, base }); slot != unit.instruction_slots.end()) {
                operand = slot->second;
            } else if (!native_instructions(sequence.target) && instruction.operands.size() == 1) {
                const auto& name = instruction.mnemonic;
                if (name == "invokestatic" || name == "call" || name == "calli" || name == "ldftn" || name == "jmp" || name == "ldtoken") {
                    bool ambiguous = false;
                    const auto fn = unit.scope.lookup_function(context.functions, instruction.operands.front(), ambiguous);
                    if (!ambiguous && fn != context.functions.end()) operand = fn->second;
                }
            }

            std::visit([&](const auto& columns) {
                std::size_t argument = 0;
                unsigned depth = 0;
                for (std::size_t i = 2; i < columns.kinds.size(); ++i) {
                    const source_span token{ base + columns.starts[i], columns.lengths[i] };
                    const auto kind = columns.kinds[i];
                    if (kind == token_kind::comma && !depth) ++argument;
                    if (kind == token_kind::open_parenthesis || kind == token_kind::open_bracket || kind == token_kind::open_brace) ++depth;
                    if (depth && (kind == token_kind::close_parenthesis || kind == token_kind::close_bracket || kind == token_kind::close_brace)) --depth;
                    if (kind == token_kind::number || kind == token_kind::wide_number || kind == token_kind::floating_number)
                        file.numbers.push_back(token);
                    if (kind != token_kind::identifier) continue;
                    const auto name = token.text(text);
                    if (define) {
                        labels.emplace(name, token);
                        file.locals.emplace(token.offset, template_binding{ token, span, binding_kind::local, "label(" + std::string(name) + ")", false, true, sequence.target });
                        file.names.push_back({ token, binding_name{ index, token.offset }, true });
                    } else if (operand && short_name(context[*operand].name) == name) {
                        file.names.push_back({ token, *operand, false });
                    } else if (sequence.bound_operands && !depth && name == register_operand_name &&
                               i + 1 < columns.kinds.size() && columns.kinds[i + 1] == token_kind::open_parenthesis) {
                        file.names.push_back({ token, instruction_use{ &register_of, type_symbol::void_type }, false });
                    } else if (const auto value = unit.instruction_values.find({ node.index, argument });
                               value != unit.instruction_values.end() && context[value->second].name == name) {
                        file.names.push_back({ token, value->second, false });
                    } else if (const auto* reg = find_register(sequence.target, name)) {
                        file.names.push_back({ token, reg, false });
                    } else if (op && uses_label(*op, instruction, argument)) {
                        operands.push_back(token);
                    }
                }
            }, lex({ base, instruction.span.text(text) }));
        }
        // A forward reference belongs to this sequence, even if another
        // function has a label with the same spelling.
        for (const auto token : operands) {
            const auto target = labels.find(token.text(text));
            if (target != labels.end()) file.names.push_back({ token, binding_name{ index, target->second.offset }, false });
        }
    }

    std::optional<instruction_slot> analysis::suggest_operands(json::array& items, std::size_t index, std::size_t byte, std::string_view statement, std::string_view word) const {
        const auto open = statement.find('(');
        auto name = statement.substr(0, open);
        name = name.substr(0, name.find_last_not_of(" \t") + 1);
        const auto* op = visible_instruction(context.files[index].scope, name);
        if (!op || op->restriction) return {};
        if (branch_operand(*op, std::ranges::count(statement, ','))) {
            const auto& file = files[index];
            const std::string_view text = *file.text;
            const auto start = byte - statement.size();
            for (const auto& [offset, binding] : file.locals) {
                if (binding.label_target != op->target || binding.scope.offset > start) continue;
                const auto end = binding.scope.offset + binding.scope.length;
                if (end < start && text.substr(end, start - end).find_first_not_of(" \r\n\t;") != text.npos) continue;
                const auto destination = binding.name.text(text);
                if (destination.starts_with(word))
                    items.push_back(json::object{ { "label", destination }, { "kind", 18 }, { "detail", binding.detail } });
            }
            if (op->target != instruction_set::x86_64 || (name != "jmp" && name != "call")) return {};
        }
        if (!native_instructions(op->target)) {
            if (op->operands == "-" || statement.find_first_of(",)", open) != statement.npos) return {};
            return referenced_slot(op->target, { {}, std::string(op->mnemonic), {} });
        }
        for (const auto& reg : assembly_registers(op->target)) {
            if (!reg.name.starts_with(word)) continue;
            items.push_back(json::object{ { "label", reg.name }, { "kind", 6 }, { "detail", instructions.localized(reg.role) } });
        }
        return {};
    }

    const assembly_opcode* analysis::callable_instruction(const namespace_scope& scope, const instruction_reference& entry) {
        const auto split = entry.name.find(' ');
        if (split == entry.name.npos) return nullptr;
        const auto owner = entry.name.substr(0, split);
        const bool visible = std::ranges::any_of(targets, [&](auto target) { return imported(scope, target); });
        for (const auto target : targets) {
            if (platform(target) != owner) continue;
            const auto* op = find_opcode(target, entry.name.substr(split + 1));
            if (!op || op->restriction) return nullptr;
            if (visible && visible_instruction(scope, op->name) != op) return nullptr;
            return op;
        }
        return nullptr;
    }

    json::object analysis::instruction_catalog::assembly_completion(const namespace_scope& scope, const assembly_opcode& op, const import_insertion& insertion) const {
        const auto space = assembly_namespace(op.target);
        json::object item{
            { "label", op.name }, { "kind", 3 }, { "detail", assembly_signature(op) },
            { "documentation", json::object{ { "kind", "markdown" }, { "value", description(op) } } }
        };
        if (imported(scope, op.target)) item["labelDetails"] = json::object{ { "description", space } };
        else insertion.attach(item, space);
        return item;
    }

    bool analysis::instruction_catalog::suggest_assembly(json::array& items, const namespace_scope& scope, std::string_view word, const import_insertion& insertion) const {
        const bool visible = std::ranges::any_of(targets, [&](auto target) { return imported(scope, target); });
        if (!visible && word.empty()) return true;
        if (visible && label.label.starts_with(word))
            items.push_back(json::object{ { "label", label.label }, { "kind", 3 }, { "detail", label.name }, { "documentation", description(label) } });

        // Interleave the sorted ranges so a short prefix cannot hide the
        // exact match for another target behind a long list of variants.
        constexpr std::size_t limit = 96;
        std::vector<std::span<const assembly_opcode>> matches;
        for (const auto target : targets) {
            if (visible && !imported(scope, target)) continue;
            const auto codes = assembly_opcodes(target);
            const auto first = std::ranges::lower_bound(codes, word, {}, &assembly_opcode::name);
            matches.emplace_back(first, codes.end());
            if (target == instruction_set::x86_64 && word.starts_with("vment") && std::string_view("vmenter").starts_with(word)) {
                for (const auto name : { "vmlaunch", "vmresume", "vmrun" }) {
                    const auto* op = find_instruction_name(target, name);
                    if (!op || op->restriction) continue;
                    auto item = assembly_completion(scope, *op, insertion);
                    item["filterText"] = "vmenter";
                    items.push_back(std::move(item));
                }
            }
        }
        std::size_t count = 0;
        for (;;) {
            const auto previous = count;
            for (auto& codes : matches) {
                while (!codes.empty() && codes.front().restriction) codes = codes.subspan(1);
                if (codes.empty() || !codes.front().name.starts_with(word)) continue;
                if (count == limit) return true;
                items.push_back(assembly_completion(scope, codes.front(), insertion));
                codes = codes.subspan(1);
                ++count;
            }
            if (count == previous) return std::string_view("vment").starts_with(word);
        }
    }
} // namespace jvav
