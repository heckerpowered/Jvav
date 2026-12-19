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

    const assembly_opcode* analysis::visible_instruction(std::size_t index, std::string_view name) const {
        const auto& scope = context.files[index].scope;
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

    json::value analysis::instruction_help(const assembly_opcode& op, std::size_t position) {
        const auto* entry = reference(op);
        if (!entry || op.restriction) return nullptr;
        const auto prefix = "instruction(" + std::string(platform(op.target)) + ") " + std::string(op.name);
        const json::object docs{ { "kind", "markdown" }, { "value", assembly_documentation(op) } };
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

    std::string analysis::assembly_documentation(const assembly_opcode& op) {
        const auto* entry = reference(op);
        auto result = "`" + std::string(assembly_namespace(op.target)) + "` · `" + std::string(op.mnemonic) + "`";
        if (entry) result += "\n\n```text\n" + std::string(entry->documentation) + "\n```";
        return result;
    }

    void analysis::index_assembly(std::size_t index, node_id node, const assembly_expression& sequence) {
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
        const auto* op = visible_instruction(index, name);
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
            items.push_back(json::object{ { "label", reg.name }, { "kind", 6 }, { "detail", reg.role } });
        }
        return {};
    }

    bool analysis::suggest_assembly(json::array& items, std::size_t index, std::string_view word, std::size_t insertion) const {
        const auto& scope = context.files[index].scope;
        const bool visible = std::ranges::any_of(targets, [&](auto target) { return imported(scope, target); });
        if (!visible && word.size() < 3) return false;
        if (visible && label.label.starts_with(word))
            items.push_back(json::object{ { "label", label.label }, { "kind", 3 }, { "detail", label.name }, { "documentation", label.documentation } });

        // Ask the client for a narrower prefix instead of serializing
        // thousands of operand tables on every keystroke.
        constexpr std::size_t limit = 96;
        std::size_t count = 0;
        for (const auto target : targets) {
            if (visible && !imported(scope, target)) continue;
            const auto space = assembly_namespace(target);
            for (const auto& op : assembly_opcodes(target)) {
                const bool alias = target == instruction_set::x86_64 && word.starts_with("vment") &&
                    (op.name == "vmlaunch" || op.name == "vmresume" || op.name == "vmrun");
                if (op.restriction || (!op.name.starts_with(word) && !alias)) continue;
                if (++count > limit) return true;
                json::object item{
                    { "label", op.name }, { "kind", 3 }, { "detail", assembly_signature(op) },
                    { "labelDetails", json::object{ { "description", space } } },
                    { "documentation", json::object{ { "kind", "markdown" }, { "value", assembly_documentation(op) } } }
                };
                if (alias) item["filterText"] = "vmenter";
                if (!visible) {
                    const auto newline = files[index].text->contains("\r\n") ? "\r\n" : "\n";
                    auto directive = "import " + std::string(space);
                    if (insertion == 0) directive += newline;
                    else directive.insert(0, newline);
                    item["additionalTextEdits"] = json::array{ json::object{
                        { "range", range(index, { insertion, 0 }) }, { "newText", directive }
                    } };
                }
                items.push_back(std::move(item));
            }
        }
        return false;
    }
} // namespace jvav
