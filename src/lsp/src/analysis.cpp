#include <analysis.h>
#include <code_analysis/binding/exceptions.h>

#include <algorithm>
#include <array>
#include <iterator>
#include <unordered_map>
#include <utility>

namespace jvav {
    using namespace mamba;

    integer_flow::bounds integer_type_bounds(type_symbol type) {
        return { integer_limit(type, "min_value"), integer_limit(type, "max_value"), {} };
    }

    namespace {
        std::size_t end_of(source_span span) {
            return span.offset + span.length;
        }

        bool omit_implicit_result_bound(const compilation_context& context, const function_symbol& fn, const function_contracts& declared, const comparison_contract& condition) {
            const bool lower = condition.operation == token_kind::greater_equals;
            if ((!lower && condition.operation != token_kind::less_equals) ||
                !condition.postcondition || condition.guard || condition.when_result_true ||
                !std::holds_alternative<result_operand>(condition.left)) return false;
            const auto* limit = std::get_if<decimal_bound>(&condition.right);
            if (!limit) return false;

            // If the result just copies a narrower parameter, the displayed
            // equality already implies that parameter's machine bounds.
            const auto& returned = fn.inferred.returned_parameters;
            if (!returned.empty() && std::ranges::all_of(returned, [&](std::size_t i) {
                const auto type = std::get<parameter_symbol>(context[fn.parameters[i]].value).type;
                if (integer_width(type) >= integer_width(fn.return_type)) return false;
                const auto bounds = integer_type_bounds(type);
                return (lower ? bounds.lower : bounds.upper) == *limit;
            })) return true;

            // For a widened magnitude such as abs(int), show the sign guarantee
            // and leave the exact machine bound available to the compiler.
            if (lower || limit->negative) return false;
            const comparison_contract nonnegative{ true, result_operand{}, token_kind::greater_equals, decimal_bound{ 0, false } };
            if (!std::ranges::contains(fn.inferred.conditions, nonnegative) &&
                !std::ranges::contains(declared.conditions, nonnegative)) return false;
            return std::ranges::any_of(fn.parameters, [&](symbol_id id) {
                const auto type = std::get<parameter_symbol>(context[id].value).type;
                const auto width = integer_width(type);
                return !is_unsigned_integer(type) && width >= integer_width(type_symbol::integer) &&
                       width < integer_width(fn.return_type) && width <= 64 &&
                       limit->magnitude == (std::uint64_t{ 1 } << (width - 1));
            });
        }

        std::string memory_requirements(const compilation_context& context, const function_symbol& fn,
                                        const function_contracts& declared, bool analyzed) {
            const auto& requirements = analyzed && !fn.inferred.memory.empty() ? fn.inferred.memory : declared.memory;
            auto name = [&](std::size_t i) {
                return i < fn.parameters.size() ? context[fn.parameters[i]].name : std::string("?");
            };
            std::string text;
            bool disjoint = false;
            for (const auto& requirement : requirements) {
                text += text.empty() ? "\n    unsafe requires " : " && ";
                const auto access = requirement.access;
                text += requirement.other ? "disjoint(" : access == instruction_kind::aligned ? "__aligned(" :
                        access == instruction_kind::writable ? "__writable(" : "__readable(";
                text += name(requirement.pointer) + ", ";
                if (requirement.other) text += name(*requirement.other) + ", ";
                if (const auto* index = std::get_if<std::size_t>(&requirement.extent)) text += name(*index);
                else text += std::to_string(std::get<decimal_bound>(requirement.extent).magnitude);
                text += ')';
                if (access == instruction_kind::writable)
                    disjoint |= std::ranges::any_of(requirements, [&](const auto& other) {
                        return other.pointer != requirement.pointer && other.access != instruction_kind::aligned;
                    });
            }
            if (disjoint) text += "\n// writes must not overlap another argument's range";
            return text;
        }

        std::string result_relations(const compilation_context& context, const function_symbol& fn) {
            const auto& summary = fn.inferred;
            auto name = [&](std::size_t i) { return context[fn.parameters[i]].name; };
            auto type = [&](std::size_t i) { return std::get<parameter_symbol>(context[fn.parameters[i]].value).type; };
            std::string text;
            if (const auto& form = summary.linear) {
                auto expression = name(form->parameter);
                if (type(form->parameter) != form->arithmetic_type)
                    expression = "(" + context.declarations.spelling(form->arithmetic_type) + ")" + expression;
                if (form->coefficient == -1) expression = "-" + expression;
                else if (form->coefficient != 1) expression += " * " + std::to_string(form->coefficient);
                if (form->offset < 0) expression += " - " + std::to_string(form->offset).substr(1);
                if (form->offset > 0) expression += " + " + std::to_string(form->offset);
                text += "\n    ensures result == " + expression;
            }
            if (summary.returned_parameters.size() > 1) {
                text += "\n    ensures ";
                for (auto i : summary.returned_parameters) {
                    if (i != summary.returned_parameters.front()) text += " || ";
                    text += "result == " + name(i);
                }
            }
            if (const auto& length = summary.length) {
                auto extent = [](type_symbol t) { return is_text(t) ? ".size()" : ".length"; };
                const auto term = std::string("result") + extent(fn.return_type);
                if (length->minimum == length->maximum) {
                    text += "\n    ensures " + term + " == " + std::to_string(length->minimum);
                } else {
                    if (length->minimum > 0)
                        text += "\n    ensures " + term + " >= " + std::to_string(length->minimum);
                    if (length->maximum) {
                        text += length->minimum > 0 ? " && " : "\n    ensures ";
                        text += term + " <= " + std::to_string(*length->maximum);
                    }
                }
                if (const auto i = length->parameter)
                    text += "\n    ensures " + term + (length->equal ? " == " : " <= ") + name(*i) + extent(type(*i));
            }
            return text;
        }

        bool continuation(unsigned char byte) {
            return (byte & 0xc0) == 0x80;
        }

        // A semantic token covers only the final identifier, even if a
        // namespace qualifier spans multiple lines.
        source_span last_identifier(source_span span, std::string_view text) {
            const auto path = span.text(text);
            const auto dot = path.rfind('.');
            if (dot == path.npos) return span;
            const auto start = path.find_first_not_of(" \t\r\n", dot + 1);
            if (start == path.npos) return { end_of(span), 0 };
            return { span.offset + start, span.length - start };
        }

        // Indices and bits in the semantic token legend below.
        enum token_type { function, parameter_name, variable, type_name, enum_name, enumerator, comment, property, number, type_parameter, keyword, operator_token };
        enum token_modifier { declaration = 1, read_only = 2 };

        token_type category(const symbol& item) {
            if (std::holds_alternative<function_symbol>(item.value)) return function;
            if (std::holds_alternative<parameter_symbol>(item.value)) return parameter_name;
            return variable;
        }

        const function_declaration* machine_body_at(const parse_result& syntax, std::string_view text, std::size_t byte) {
            if (syntax.machines.architectures.empty() && syntax.machines.instructions.empty()) return nullptr;
            const auto& tree = syntax.tree;
            for (const auto id : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* fn = std::get_if<function_declaration>(&tree[id].value);
                if (!fn || fn->machine_target.empty() || !fn->body()) continue;
                const auto span = tree[*fn->body()].span;
                if (byte < span.offset || byte > end_of(span)) continue;
                if (byte < end_of(span) || !span.text(text).ends_with('}')) return fn;
            }
            return nullptr;
        }

        bool in_member_signature(const machine::architecture& arch, const syntax_tree& tree, std::string_view before_colon) {
            const auto colon = before_colon.size();
            if (colon < arch.span.offset) return false;
            for (const auto& hook : arch.hooks) {
                if (colon < hook.id.span.offset || colon >= end_of(hook.span)) continue;
                if (!hook.code.function) return true;
                const auto* body = std::get<function_declaration>(tree[*hook.code.function].value).body();
                return body && colon < tree[*body].span.offset;
            }
            if (arch.complete) return false;
            // A partially typed parameter can keep the entire hook out of the tree.
            const auto body = before_colon.substr(arch.span.offset);
            const auto pending = body.substr(body.find_last_of("{};") + 1);
            return pending.contains("fun ") || pending.contains("fun\t");
        }
    } // namespace

    json::object analysis::capabilities() {
        return {
            { "positionEncoding", "utf-16" },
            { "textDocumentSync", 1 }, // Full snapshots, including unsaved changes.
            { "hoverProvider", true },
            { "definitionProvider", true },
            { "referencesProvider", true },
            { "documentSymbolProvider", true },
            { "completionProvider", json::object{ { "triggerCharacters", json::array{ ":", ".", "_", " ", "(", ",", "<" } } } },
            { "inlayHintProvider", true },
            { "renameProvider", json::object{ { "prepareProvider", true } } },
            { "codeLensProvider", json::object{ { "resolveProvider", false } } },
            { "codeActionProvider", json::object{ { "codeActionKinds", json::array{ "quickfix", "refactor.rewrite", "refactor.extract" } } } },
            { "experimental", json::object{ { "templateExpansion", true }, { "analyzeFunction", true }, { "compareFunction", true } } },
            { "signatureHelpProvider", json::object{ { "triggerCharacters", json::array{ "<", ",", "(", ":" } },
                                                     { "retriggerCharacters", json::array{ ">", ")" } } } },
            { "semanticTokensProvider", json::object{
                { "legend", json::object{
                    { "tokenTypes", json::array{ "function", "parameter", "variable", "type", "enum", "enumMember", "comment", "property", "number", "typeParameter", "keyword", "operator" } },
                    { "tokenModifiers", json::array{ "declaration", "readonly" } }
                } },
                { "full", true }
            } }
        };
    }

    analysis::analysis(const mamba::language_pack& language) : compilation(language, true), context(compilation.result()) {}

    std::span<const analysis::builtin_member> analysis::integer_type_members() {
        static constexpr builtin_member limits[] = {
            { "min_value", {}, "The smallest value representable by this integer type." },
            { "max_value", {}, "The largest value representable by this integer type." }
        };
        return limits;
    }

    std::span<const analysis::builtin_member> analysis::builtin_members(type_symbol receiver) {
        if (is_text(receiver)) {
            static constexpr auto members = [](std::string_view view) {
                return std::array{
                    builtin_member{ "size", "usize", "Number of code units, available in constant time.", "()" },
                    builtin_member{ "byte_size", "usize", "Number of bytes in the encoded text.", "()" },
                    builtin_member{ "empty", "bool", "True when the text contains no code units.", "()" },
                    builtin_member{ "code_units", view, "Shares the entire encoded text without copying.", "()" },
                    builtin_member{ "is_boundary", "bool", "True at a scalar boundary, including the end.", "(index: usize)" },
                    builtin_member{ "slice", view, "Shares the code units in [first, end). Both endpoints must be Unicode scalar boundaries.", "(first: usize, end: usize)" }
                };
            };
            static constexpr auto utf8 = members("string_view");
            static constexpr auto utf16 = members("string16_view");
            static constexpr auto utf32 = members("string32_view");
            if (owning_string(receiver) == type_symbol::string16) return utf16;
            if (owning_string(receiver) == type_symbol::string32) return utf32;
            return utf8;
        }
        static constexpr builtin_member array[] = {
            { "length", "int", "The number of elements in this array. Valid indices start at zero and are less than `length`." }
        };
        static constexpr builtin_member fixed[] = {
            { "length", "usize", "The compile-time number of elements in this inline array." }
        };
        static constexpr builtin_member reg[] = {
            { "encoding", "uint32", "The unsigned instruction encoding of this register. Its position in a register array can differ from its encoding." }
        };
        static constexpr builtin_member operand[] = {
            { "bit_width", "int", "The number of bits in this integer component. A wide integer can be split into several components." },
            { "is_signed", "bool", "True if the original integer type is signed. This applies to every component of the integer." },
            { "is_constant", "bool", "True if this operand has a known integer value at instruction selection." },
            { "constant", "uint64", "The constant bits of this operand. Check `is_constant` before reading them." },
            { "operation", "operation", "The operation that produced this operand. Compare it with a member of `std.intrinsic.operation`." },
            { "left", "operand", "The left input of the binary operation that produced this operand." },
            { "right", "operand", "The right input of the binary operation that produced this operand." },
            { "use_register", "operand", "Requires this operand to occupy the specified physical register, as in `right.use_register(x0)`.", "(location: register)", type_symbol::register_value },
            { "use_register", "operand", "Restricts this operand to a named register array, as in `right.use_register(low)`. The allocator chooses a register from that array.", "(registers: register[])", array_of(type_symbol::register_value) }
        };
        if (is_fixed_array(receiver)) return fixed;
        if (is_array_type(receiver)) return array;
        if (receiver == type_symbol::register_value) return reg;
        if (receiver == type_symbol::machine_operand) return operand;
        return {};
    }

    void analysis::update(const documents& inputs) {
        std::vector<source_revision> revisions;
        std::vector<file> next;
        next.reserve(inputs.size());
        revisions.reserve(inputs.size());
        bool changed = inputs.size() != files.size();

        // Both lists are in URI order. Editor and disk snapshots can share
        // identical bytes even when opening or closing replaces the buffer.
        std::size_t old = 0;
        for (const auto& [uri, input] : inputs) {
            const auto& text = input.text();
            while (old < files.size() && files[old].uri < uri) ++old;
            if (old < files.size() && files[old].uri == uri) {
                const auto index = old++;
                auto& prior = files[index];
                if (prior.text == text || *prior.text == *text) {
                    prior.text = text;
                    revisions.push_back({ *text, index });
                    next.push_back(std::move(prior));
                    continue;
                }
            }

            changed = true;
            revisions.push_back({ *text, std::nullopt });
            auto& source = next.emplace_back(file{ uri, text, {}, {}, {} });
            // A four-byte UTF-8 sequence contributes two UTF-16 units.
            for (std::size_t i = 1; i < text->size(); ++i) {
                if (continuation((*text)[i]) && static_cast<unsigned char>((*text)[i - 1]) < 0xf0) {
                    source.extra_bytes.push_back(i);
                }
            }
        }
        files = std::move(next);
        if (!changed) return;
        const auto rebound = compilation.update(revisions);
        record_templates.clear();
        concept_names.clear();
        for (std::size_t i = 0; i < files.size(); ++i) {
            const auto& unit = context.files[i];
            for (const auto& decl : unit.syntax.tree.concepts) if (decl.name.length && decl.condition)
                concept_names.emplace(qualify(unit.scope.name, decl.name.text(*files[i].text)), binding_name{ i, decl.name.offset });
            for (const auto& [node, info] : unit.template_definitions) {
                if (info.primary != template_source{ i, node }) continue;
                const auto* record = std::get_if<native_type_declaration>(&definition(info.primary).value);
                if (record) record_templates.emplace(qualify(unit.scope.name, record->name.text(*files[i].text)), info.primary);
            }
        }
        for (const auto i : rebound) index_names(i);
    }

    void analysis::index_names(std::size_t i) {
        auto& names = files[i].names;
        auto& numbers = files[i].numbers;
        names.clear();
        files[i].locals.clear();
        numbers.clear();
        const auto& unit = context.files[i];
        // Default expressions are bound in generated bodies. Use the bound
        // copy for lookup, and point captures back to the source parameter.
        std::unordered_map<std::size_t, std::size_t> default_nodes;
        auto& captures = files[i].capture_sources;
        captures.clear();
        for (const auto& [node, closure] : unit.closures) {
            for (const auto& capture : closure.captures) captures.emplace(capture.parameter.index, capture.source);
        }
        for (std::size_t j = 0; j < unit.symbols.size(); ++j) {
            if (const auto* fn = std::get_if<function_symbol>(&unit.symbols[j].value)) {
                if (fn->declaration.index > unit.syntax.tree.root.index) continue;
                const auto& declaration = std::get<function_declaration>(unit.syntax.tree[fn->declaration].value);
                if (declaration.is_lambda || !declaration.machine_target.empty()) continue;
            } else if (const auto* param = std::get_if<parameter_symbol>(&unit.symbols[j].value)) {
                const auto& owner = std::get<function_symbol>(context[param->function].value);
                if (captures.contains(j) || owner.default_inputs || context.function_syntax(param->function).template_origin) continue;
                if (const auto helper = param->default_function) {
                    const auto& fn = std::get<function_symbol>(context[*helper].value);
                    const auto& declaration = context.function_syntax(param->function);
                    const auto position = std::ranges::find(owner.parameters, j, &symbol_id::index) - owner.parameters.begin();
                    const auto& p = declaration.parameters[position];
                    const auto& tree = unit.syntax.tree;
                    const auto body = *context.function_syntax(*helper).body();
                    const auto result = std::get<block_statement>(tree[body].value).statements.front();
                    const auto root = *std::get<return_statement>(tree[result].value).expression;
                    for (std::size_t n = 0; n < p.default_nodes; ++n)
                        default_nodes.emplace(p.default_value->index - n, root.index - n);
                    for (std::size_t n = 0; n < fn.parameters.size(); ++n)
                        captures.emplace(fn.parameters[n].index, owner.parameters[(*fn.default_inputs)[n]]);
                }
            } else if (const auto* var = std::get_if<variable_symbol>(&unit.symbols[j].value)) {
                if (var->declaration.index > unit.syntax.tree.root.index || unit.symbols[j].is_match_subject()) continue;
            }
            const auto span = unit.symbols[j].name_span;
            if (span.length) names.push_back({ span, symbol_id{ i, j }, true });
        }
        const std::string_view text = *files[i].text;
        const auto& declarations = context.declarations;
        auto machine_callee = [&](symbol_id id) {
            const auto& fn = context.function_syntax(id);
            auto key = context[id].name;
            for (const auto& arg : fn.parameters) key += ":" + arg.machine_type;
            return machine_name{ fn.machine_target, std::move(key), fn.is_instruction ? machine_kind::instruction : machine_kind::member };
        };
        auto index_target = [&](source_span receiver, source_span method) {
            names.push_back({ receiver, target_access::receiver, false });
            names.push_back({ method, method.text(text) == "supports" ? target_access::supports : target_access::incomplete, false });
        };
        auto index_member = [&](source_span span, type_symbol receiver, type_symbol argument = type_symbol::error) {
            if (is_struct_pointer(receiver)) receiver = pointee(receiver);
            if (is_struct_type(receiver) || is_class_type(receiver)) {
                if (const auto field = find_field(receiver, span.text(text))) names.push_back({ span, *field, false });
                return;
            }
            if (is_machine_record(receiver)) {
                const auto& fields = context.record(receiver).syntax.fields;
                const auto found = std::ranges::find_if(fields, [&](const auto& field) { return field.id.text == span.text(text); });
                record_member member{ receiver, {} };
                if (found != fields.end()) member.index = found - fields.begin();
                names.push_back({ span, member, false });
                return;
            }
            const auto members = builtin_members(receiver);
            if (members.empty()) return;
            const auto found = std::ranges::find_if(members, [&](const builtin_member& member) {
                return member.name == span.text(text) && (argument == type_symbol::error || member.argument == argument);
            });
            names.push_back({ span, member_access{ receiver, found == members.end() ? nullptr : &*found }, false });
        };
        auto index_type = [&](source_span span, bool machine_scope = false) {
            const auto spelling = path_name(span.text(text));
            if (!machine_scope && spelling.find_first_of("<*[(?") != spelling.npos) {
                index_type_names(i, span);
                return;
            }
            const auto identifier = spelling.starts_with("bitint(") || spelling.starts_with("ubitint(")
                ? source_span{ span.offset, spelling.find('(') } : last_identifier(span, text);
            if (!identifier.length) return;
            if (const auto scalar = declarations.named_type(unit.scope, spelling)) {
                names.push_back({ identifier, scalar_name{ *scalar }, false });
                return;
            }
            bool ambiguous = false;
            const auto type = machine_scope && spelling == "operand" ? type_symbol::machine_operand : declarations.resolve(unit.scope, spelling, ambiguous);
            names.push_back({ identifier, type, false });
        };

        auto index_integer_limit = [&](const qualified_name_expression& name) {
            const auto qualifier = path_name(name.qualifier.text(text));
            bool ambiguous = false;
            const auto type = declarations.resolve(unit.scope, qualifier, ambiguous);
            if (!integer_limit(type, "min_value") || declarations.scalar(unit.scope, qualifier)) return;
            const auto members = integer_type_members();
            const auto found = std::ranges::find(members, name.member.text(text), &builtin_member::name);
            names.push_back({ name.member, member_access{ type, found == members.end() ? nullptr : &*found }, false });
        };
        for (const auto& name : unit.syntax.integer_bound_names) {
            index_type(name.qualifier);
            index_integer_limit(name);
        }

        // Types and instructions have no ordinary symbol ID. Index them
        // alongside bindings so hover and semantic tokens use the same spans.
        const auto& nodes = unit.syntax.tree.nodes;
        auto source_symbol = [&](std::size_t index) {
            auto id = unit.symbol_for({ index });
            if (id) return std::optional{ source_binding(*id) };
            return id;
        };
        for (std::size_t origin = 0; origin < unit.syntax.tree.root.index; ++origin) {
            const auto j = default_nodes.contains(origin) ? default_nodes.at(origin) : origin;
            const auto& syntax = nodes[j];
            const auto& value = syntax.value;
            if (const auto constant = unit.constant_references.find(j); constant != unit.constant_references.end()) {
                names.push_back({ last_identifier(syntax.span, text), constant->second, false });
            } else if (const auto address = unit.function_addresses.find(j); address != unit.function_addresses.end()) {
                names.push_back({ last_identifier(syntax.span, text), address->second, false });
            } else if (const auto* lambda = std::get_if<lambda_expression>(&value)) {
                const auto& decl = std::get<function_declaration>(nodes[lambda->declaration.index].value);
                if (decl.name.text(text) == "->") names.push_back({ decl.name, closure_site{ j }, false });
            } else if (const auto* layout = std::get_if<layout_expression>(&value)) {
                if (layout->type.length) index_type(layout->type);
                index_layout(i, j, *layout);
            } else if (const auto* sequence = std::get_if<assembly_expression>(&value)) {
                index_assembly(i, { j }, *sequence);
            } else if (const auto* literal = std::get_if<literal_expression>(&value)) {
                const auto type = type_of(*literal);
                if (type == type_symbol::integer || type == type_symbol::real) numbers.push_back(syntax.span);
            } else if (const auto* fun = std::get_if<function_declaration>(&value)) {
                const bool machine_member = !fun->machine_target.empty() && !fun->is_instruction;
                for (const auto& param : fun->parameters) {
                    if (!param.type.length) continue;
                    const auto group = machine::lookup_register_array(context, fun->machine_target, param.machine_type);
                    if (group) names.push_back({ param.type, *group, false });
                    else if (const auto type = machine::lookup_record(context, fun->machine_target, param.machine_type); is_machine_record(type)) {
                        names.push_back({ param.type, type, false });
                    }
                    else index_type(param.type, machine_member);
                }
                if (fun->return_type) index_type(*fun->return_type, machine_member);
            } else if (const auto* var = std::get_if<variable_declaration>(&value)) {
                if (!var->type) continue;
                const auto id = source_symbol(j);
                const auto* bound = id ? std::get_if<variable_symbol>(&context[*id].value) : nullptr;
                if (bound && bound->type && is_machine_record(*bound->type)) names.push_back({ *var->type, *bound->type, false });
                else index_type(*var->type, bound && bound->type == type_symbol::machine_operand);
            } else if (const auto* unary = std::get_if<unary_expression>(&value)) {
                if (unary->operation == token_kind::open_parenthesis) index_type(unary->operator_span);
                if (unary->operation == token_kind::dot) {
                    const auto* operand = unit.expression_for(unary->operand);
                    const auto* bound = unit.expression_for({ j });
                    if (bound && !bound->operation && is_enum_type(bound->type)) {
                        index_type(unit.syntax.tree[unary->operand].span);
                        if (const auto* ordinal = std::get_if<std::int32_t>(&bound->constant))
                            names.push_back({ unary->operator_span, enum_member{ bound->type, static_cast<std::size_t>(*ordinal) }, false });
                    } else if (operand) index_member(unary->operator_span, operand->type);
                }
            } else if (const auto* decl = std::get_if<scalar_declaration>(&value)) {
                if (const auto scalar = declarations.named_type(unit.scope, decl->name.text(text)))
                    names.push_back({ decl->name, scalar_name{ *scalar }, true });
                index_type(decl->base);
            } else if (const auto* decl = std::get_if<native_type_declaration>(&value)) {
                if (decl->is_union || decl->alignment || decl->packing) index_layout_modifiers(i, syntax.span, decl->name);
                auto receiver = type_symbol::error;
                if (decl->patterns.empty()) {
                    const auto found = declarations.types.find(qualify(unit.scope.name, decl->name.text(text)));
                    if (found != declarations.types.end() && is_native_type(found->second)) {
                        const auto& entry = declarations.native_definition(found->second);
                        if (entry.file_index == i && entry.node_index == j) receiver = found->second;
                    }
                }
                if (decl->fields) {
                    for (std::size_t k = 0; k < decl->fields->size(); ++k) {
                        const auto& field = decl->fields->at(k);
                        if (field.name.length) names.push_back({ field.name, field_name{ { i, j }, k, receiver }, true });
                        index_type(field.type);
                    }
                }
                if (!decl->patterns.empty()) names.push_back({ decl->name, template_source{ i, j }, true });
                else if (receiver != type_symbol::error) names.push_back({ decl->name, receiver, true });
            } else if (const auto* decl = std::get_if<enum_declaration>(&value)) {
                const auto found = declarations.types.find(qualify(unit.scope.name, decl->name.text(text)));
                if (found == declarations.types.end()) continue;
                const auto type = found->second;
                if (!is_enum_type(type)) continue;
                const auto& definition = declarations.definition(type);
                if (definition.file_index != i || definition.node_index != j) continue;
                names.push_back({ decl->name, type, true });
                for (std::size_t k = 0; k < decl->members.size(); ++k) {
                    names.push_back({ decl->members[k], enum_member{ type, k }, true });
                }
            } else if (const auto* name = std::get_if<qualified_name_expression>(&value)) {
                if (const auto target = source_symbol(j)) {
                    names.push_back({ name->qualifier, *target, false });
                    const auto& symbol = context[*target].value;
                    if (const auto* var = std::get_if<variable_symbol>(&symbol); var && var->type) {
                        index_member(name->member, *var->type);
                    } else if (const auto* parameter = std::get_if<parameter_symbol>(&symbol)) {
                        if (is_text(parameter->type) || is_struct_pointer(parameter->type) || is_struct_type(parameter->type) || is_class_type(parameter->type) || parameter->type == type_symbol::machine_operand || is_machine_record(parameter->type)) {
                            index_member(name->member, parameter->type);
                            continue;
                        }
                        const auto& fn = context.function_syntax(parameter->function);
                        const auto& parameters = std::get<function_symbol>(context[parameter->function].value).parameters;
                        const auto position = std::ranges::find(parameters, *target) - parameters.begin();
                        if (machine::lookup_register_array(context, fn.machine_target, fn.parameters[position].machine_type)) {
                            index_member(name->member, type_symbol::register_value);
                        }
                    }
                    continue;
                }
                if (name->qualifier.text(text) == "target" && machine_body_at(unit.syntax, text, name->dot_offset)) {
                    index_target(name->qualifier, name->member);
                    continue;
                }
                if (name->path_prefix) continue;
                index_type(name->qualifier);
                index_integer_limit(*name);
                const auto* bound = unit.expression_for({ j });
                if (!bound || !is_enum_type(bound->type)) continue;
                if (const auto* ordinal = std::get_if<std::int32_t>(&bound->constant)) {
                    names.push_back({ name->member, enum_member{ bound->type, static_cast<std::size_t>(*ordinal) }, false });
                }
            } else {
                const auto* call = std::get_if<call_expression>(&value);
                if (!call && !std::holds_alternative<name_expression>(value)) continue;
                if (call && call->invoke_value) continue;
                if (call && text_instruction(call->instruction)) {
                    if (call->instruction == instruction_kind::text_construct) index_type(call->name);
                    else if (const auto* receiver = unit.expression_for(call->arguments.front())) index_member(call->name, receiver->type);
                    continue;
                }
                if (call && call->instruction == instruction_kind::supports) {
                    // The parser stores a single span, including any trivia between the identifiers.
                    constexpr std::string_view receiver = "target", method = "supports";
                    index_target({ call->name.offset, receiver.size() }, { end_of(call->name) - method.size(), method.size() });
                    continue;
                }
                if (call && call->instruction == instruction_kind::use_register && !call->arguments.empty()) {
                    const auto* operand = unit.expression_for(call->arguments.front());
                    const auto* argument = call->arguments.size() > 1 ? unit.expression_for(call->arguments[1]) : nullptr;
                    if (operand && operand->type == type_symbol::machine_operand) index_member(call->name, operand->type, argument ? argument->type : type_symbol::error);
                    continue;
                }
                const auto span = call ? last_identifier(call->name, text) : syntax.span;
                if (!span.length) continue;
                if (call && unit.instruction_calls.contains(j)) {
                    const auto& ins = context.instruction_syntax(unit.instruction_calls.at(j).form);
                    machine_name callee{ ins.target.text, machine::signature(ins), machine_kind::instruction };
                    names.push_back({ span, instruction_site{ std::move(callee), j }, false });
                    continue;
                }
                const auto target = source_symbol(j);
                if (target && context[*target].is_match_subject()) continue;
                if (call && !target) {
                    if (auto indirect = indirect_target(i, j, *call)) {
                        names.push_back({ span, *indirect, false, {}, is_function_pointer(binding_type(*indirect)) });
                        continue;
                    }
                }
                if (target) {
                    if (call && !call->labels.empty()) {
                        const auto params = label_parameters(*target);
                        call->for_each_bound_label([&](source_span label, std::size_t position) {
                            if (position < params.size()) names.push_back({ label, params[position], false });
                        });
                    }
                    if (call && context.function_syntax(*target).is_static) {
                        const auto dot = call->name.text(text).rfind('.');
                        if (dot != text.npos) index_type({ call->name.offset, dot });
                    }
                    if (call && !context.function_syntax(*target).machine_target.empty()) {
                        const auto overloads = unit.machine_overloads.find(j);
                        if (overloads == unit.machine_overloads.end() || overloads->second.size() < 2) {
                            names.push_back({ span, machine_callee(*target), false });
                        } else {
                            machine_overloads candidates;
                            for (const auto id : overloads->second) candidates.push_back(machine_callee(id));
                            names.push_back({ span, std::move(candidates), false });
                        }
                        continue;
                    }
                    names.push_back({ span, *target, false });
                    continue;
                }
                if (const auto* ref = std::get_if<name_expression>(&value); ref && ref->template_argument) {
                    index_type_names(i, span);
                    continue;
                }
                if (call) {
                    const auto* bound = unit.expression_for({ j });
                    if (bound && bound->scalar) {
                        names.push_back({ span, scalar_name{ *bound->scalar }, false });
                        continue;
                    }
                    // Constructors resolve to the type itself, without a function symbol.
                    if (const auto it = unit.record_constructors.find(j); it != unit.record_constructors.end()) {
                        names.push_back({ span, it->second, false });
                        continue;
                    }
                    if (bound && (is_machine_record(bound->type) || is_struct_type(bound->type) || is_class_type(bound->type))) {
                        names.push_back({ span, bound->type, false });
                        continue;
                    }
                    if (call->method) {
                        const auto* receiver = unit.expression_for(call->arguments.front());
                        bool ambiguous = false;
                        if (receiver) {
                            if (auto id = context.lookup_extension(unit.scope, receiver->type, receiver->scalar, call->name.text(text), ambiguous))
                                names.push_back({ span, *id, false });
                        }
                        continue;
                    }
                    // Failed deduction still leaves a navigable primary.
                    if (const auto primary = lookup_template(i, path_name(call->name.text(text)))) {
                        if (const auto id = context.files[primary->file_index].symbol_for({ primary->node_index }))
                            names.push_back({ span, *id, false });
                        else names.push_back({ span, *primary, false });
                        continue;
                    }
                }
                const auto spelling = span.text(text);
                if (!spelling.starts_with("__")) continue;
                const auto* entry = find_instruction(spelling);
                if (!entry) continue;
                const auto* operand = call && !call->arguments.empty() ? unit.expression_for(call->arguments.front()) : nullptr;
                names.push_back({ span, instruction_use{ entry, operand ? operand->type : type_symbol::error }, false });
            }
        }
        for (const auto& arch : unit.syntax.machines.architectures) {
            names.push_back({ arch.id.span, machine_name{ arch.id.text, {}, machine_kind::architecture }, true });
            for (const auto& structure : arch.records) {
                const auto type = machine::lookup_record(context, arch.id.text, structure.id.text);
                if (!is_machine_record(type)) continue;
                const auto& record = context.record(type);
                if (record.file_index != i || record.syntax.id.span.offset != structure.id.span.offset) continue;
                names.push_back({ structure.id.span, type, true });
                for (std::size_t k = 0; k < structure.fields.size(); ++k) {
                    const auto& field = structure.fields[k];
                    names.push_back({ field.id.span, record_member{ type, k }, true });
                    const auto array = machine::lookup_register_array(context, arch.id.text, field.type.text);
                    if (array) names.push_back({ field.type.span, *array, false });
                    else index_type(field.type.span);
                }
            }
            for (const auto& space : arch.spaces) {
                if (space.id.text != "program" && space.id.text != "data" && space.id.text != "stack") continue;
                names.push_back({ space.id.span, machine_name{ arch.id.text, space.id.text, machine_kind::address_space }, true });
                if (!space.type.text.empty()) index_type(space.type.span);
            }
            for (const auto& reg : arch.registers) {
                if (!reg.alias) continue;
                const auto& base = reg.alias->parent;
                const auto parent = std::ranges::find_if(arch.registers, [&](const auto& item) { return item.id.text == base.text; });
                if (parent == arch.registers.end()) continue;
                if (const auto id = unit.symbol_for(parent->declaration)) names.push_back({ base.span, *id, false });
            }
            if (arch.base) names.push_back({ arch.base->span, machine_name{ arch.base->text, {}, machine_kind::architecture }, false });
            for (const auto& hook : arch.hooks) {
                names.push_back({ hook.id.span, machine_name{ arch.id.text, machine::signature(hook), machine_kind::member }, true });
                if (hook.code.function) continue;
                // A contract has a signature but no function body or parameter symbols.
                for (const auto& param : hook.parameters) {
                    names.push_back({ param.id.span, contract_parameter{ std::string(param.type.span.text(text)) }, true });
                    if (param.type.text == "operand") index_type(param.type.span, true);
                }
                if (hook.result) index_type(hook.result->span, true);
            }
        }
        for (const auto& ins : unit.syntax.machines.instructions) {
            names.push_back({ ins.target.span, machine_name{ ins.target.text, {}, machine_kind::architecture }, false });
            names.push_back({ ins.id.span, machine_name{ ins.target.text, machine::signature(ins), machine_kind::instruction }, true });
            index_instruction_commands(i, ins);
            for (const auto& action : ins.stack) index_type(action.type.span);
        }
        index_templates(i);
        index_selections(i);
        // A source binding takes precedence over a provisional type lookup at
        // the same offset. Emit at most one semantic token per identifier.
        std::ranges::reverse(names);
        std::ranges::stable_sort(names, {}, [](const auto& name) { return name.span.offset; });
        const auto duplicates = std::ranges::unique(names, {}, [](const auto& name) { return name.span.offset; });
        names.erase(duplicates.begin(), duplicates.end());
        std::ranges::sort(numbers, {}, &source_span::offset);
        const auto repeated = std::ranges::unique(numbers, {}, &source_span::offset);
        numbers.erase(repeated.begin(), repeated.end());
        for (std::size_t j = 0; j < unit.syntax.tree.root.index; ++j) {
            const auto* loop = std::get_if<pack_iteration>(&nodes[j].value);
            if (!loop) continue;
            const auto* pack = files[i].name_at(loop->pack.offset);
            if (!pack) continue;
            std::size_t offset;
            if (const auto* id = std::get_if<symbol_id>(&pack->target)) offset = context[*id].name_span.offset;
            else if (const auto* binding = std::get_if<binding_name>(&pack->target)) offset = binding->offset;
            else continue;
            auto& types = files[i].parameter_types;
            if (types.contains(offset)) types[loop->element.offset] = types.at(offset);
        }
    }

    std::size_t analysis::file::utf16_offset(std::size_t byte) const {
        const auto next = std::ranges::lower_bound(extra_bytes, byte);
        return byte - (next - extra_bytes.begin());
    }

    std::size_t analysis::byte_offset(std::size_t index, const json::value& position) const {
        const auto& text = *files[index].text;
        const auto& starts = context.files[index].syntax.lexical.line_starts;
        const auto line = position.at("line").to_number<std::size_t>();
        const auto column = position.at("character").to_number<std::size_t>();
        if (line >= starts.size()) return text.size();
        auto byte = starts[line];
        const auto end = line + 1 < starts.size() ? starts[line + 1] : text.size();
        auto remaining = column;
        while (byte < end && remaining && text[byte] != '\r' && text[byte] != '\n') {
            const auto units = static_cast<unsigned char>(text[byte]) >= 0xf0 ? 2u : 1u;
            if (remaining < units) break;
            remaining -= units;
            do {
                ++byte;
            } while (byte < end && continuation(text[byte]));
        }
        return byte;
    }

    json::object analysis::range(std::size_t index, source_span span) const {
        const auto& source = files[index];
        const auto& starts = context.files[index].syntax.lexical.line_starts;
        auto position = [&](std::size_t byte) {
            const auto row = std::ranges::upper_bound(starts, byte) - starts.begin() - 1;
            return json::object{
                { "line", row }, { "character", source.utf16_offset(byte) - source.utf16_offset(starts[row]) }
            };
        };
        return { { "start", position(span.offset) }, { "end", position(end_of(span)) } };
    }

    json::object analysis::location(std::size_t index, source_span span) const {
        return { { "uri", files[index].uri }, { "range", range(index, span) } };
    }

    json::array analysis::diagnostics(std::size_t index) const {
        json::array result;
        const std::string_view text = *files[index].text;
        auto publish = [&](std::size_t owner, diagnostic_view view, const binding_diagnostic* binding) {
            auto [span, message, severity] = view;
            json::array related;
            std::string explanation;
            if (binding) {
                for (const auto& note : binding->notes)
                    related.push_back(json::object{ { "location", location(owner, note.span) }, { "message", note.message } });
            }
            if (binding && binding->has_context()) {
                auto detail = explain_template(context, owner, *binding,
                    [&](std::size_t file) -> std::string_view { return *files[file].text; });
                if (binding->argument && binding->argument->file_index == index) {
                    span = binding->argument->span;
                } else if (owner != index) {
                    if (!detail.caller || detail.caller->file_index != index) return;
                    related.push_back(json::object{ { "location", location(owner, span) }, { "message", message } });
                    span = detail.caller->call;
                }
                explanation = std::move(detail.message);
                message = explanation;
                for (const auto& note : detail.related) {
                    related.push_back(json::object{ { "location", location(note.file_index, note.span) },
                        { "message", note.message } });
                }
            }
            // Underline each Unicode character just once, including both halves
            // of a surrogate pair, even when the lexer reports individual bytes.
            if (span.offset < text.size() && continuation(text[span.offset])) return;
            while (end_of(span) < text.size() && continuation(text[end_of(span)])) ++span.length;
            json::object diagnostic{
                { "range", range(index, span) }, { "message", message }, { "source", "Jvav" },
                { "severity", severity == diagnostic_severity::error ? 1 : 2 }
            };
            if (!related.empty()) diagnostic["relatedInformation"] = std::move(related);
            result.push_back(std::move(diagnostic));
        };
        for (const auto& item : detailed_diagnostics_for(context.files[index])) publish(index, item.diagnostic, item.binding);
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            if (i == index) continue;
            for (const auto& item : context.files[i].binding_diagnostics) {
                if ((item.instance || item.argument) && item.severity == diagnostic_severity::error)
                    publish(i, { item.span, item.message, item.severity }, &item);
            }
        }
        return result;
    }

    const analysis::occurrence* analysis::file::name_at(std::size_t byte) const {
        const auto next = std::ranges::upper_bound(names, byte, {}, [](const auto& name) { return name.span.offset; });
        if (next == names.begin()) return nullptr;
        const auto& name = *std::prev(next);
        return byte <= end_of(name.span) ? &name : nullptr;
    }

    analysis::call_context analysis::file::call_at(std::size_t open) const {
        if (open == std::string_view::npos || text->at(open) != '(') return call_context::ordinary;
        const auto end = std::string_view(*text).substr(0, open).find_last_not_of(" \t\r\n");
        const auto* name = end != std::string_view::npos ? name_at(end) : nullptr;
        if (!name) return call_context::ordinary;
        const auto* target = std::get_if<target_access>(&name->target);
        if (target && *target == target_access::supports) return call_context::feature_query;
        const auto* access = std::get_if<member_access>(&name->target);
        if (access && access->receiver == type_symbol::machine_operand && name->span.text(*text) == "use_register") return call_context::register_request;
        return call_context::ordinary;
    }

    std::string analysis::signature(symbol_id id, signature_format format, const proof::report* facts) const {
        const auto& item = context[id];
        auto display_type = [&](type_symbol type, std::optional<source_span> annotation) {
            // Preserve the spelling chosen by the author even though aliases
            // have no separate identity in the bound signature.
            if (annotation && is_function_pointer(type)) {
                const auto written = annotation->text(*files[id.file_index].text);
                if (written.contains("->")) {
                    // A template can bind (T) -> T as (int) -> int. Keep the
                    // source's parameter names only if the type still agrees.
                    bool ambiguous = false;
                    if (context.declarations.resolve(context.files[id.file_index].scope, path_name(written), ambiguous) == type)
                        return std::string(written);
                    return context.declarations.spelling(type);
                }
            }
            if (annotation && !context.declarations.scalars.empty()) {
                auto name = path_name(annotation->text(*files[id.file_index].text));
                const auto entry = context.declarations.named_type(context.files[id.file_index].scope, name);
                if (entry && context.declarations.scalars[*entry].kind == scalar_kind::alias) return name;
            }
            if (item.scalar) return context.declarations.scalars[*item.scalar].name;
            return is_machine_record(type) ? context.record(type).syntax.id.text : context.declarations.spelling(type);
        };
        if (const auto* fun = std::get_if<function_symbol>(&item.value)) {
            std::string result;
            const auto& declaration = context.function_syntax(id);
            if (!declaration.patterns.empty()) return template_header({ id.file_index, fun->declaration.index });
            const bool analyzed = declaration.body() && context.files[id.file_index].flow_for(fun->declaration);
            if (declaration.contracts.file_private) result = "private ";
            if (const auto* external = declaration.external()) {
                result += "extern ";
                result += external->abi_name.text(*files[id.file_index].text);
                result += ' ';
            } else if (declaration.declared_pure || (analyzed && fun->inferred_pure)) {
                result += "pure ";
            }
            if (declaration.evaluation == evaluation_policy::constant_capable) result += "constexpr ";
            if (declaration.evaluation == evaluation_policy::immediate) result += "consteval ";
            if (declaration.inlining == inline_policy::preferred) result += "inline ";
            if (declaration.inlining == inline_policy::required) result += "forceinline ";
            if (declaration.contracts.constant_time) result += "constant_time ";
            if (declaration.contracts.noalloc || (analyzed && fun->inferred_noalloc)) result += "noalloc ";
            if (declaration.contracts.isolated || (analyzed && fun->inferred_isolated)) result += "isolated ";
            if (declaration.contracts.noreturn || (analyzed && fun->inferred_noreturn)) result += "noreturn ";
            if (declaration.contracts.nodiscard) result += "nodiscard ";
            if (declaration.unsafe_call) result += "unsafe ";
            if (declaration.declared_noexcept || (analyzed && fun->is_noexcept())) result += "noexcept ";
            if (declaration.is_static) result += "static ";
            else if (declaration.has_receiver() && !declaration.extension) result += fun->mutable_receiver ? "mut " : "view ";
            result += "fun ";
            if (declaration.extension) {
                const auto& receiver = context[fun->parameters.front()];
                result += receiver.scalar ? context.declarations.scalars[*receiver.scalar].name :
                    context.declarations.spelling(std::get<parameter_symbol>(receiver.value).type);
                result += ".";
            }
            const auto name = declaration.name.text(*files[id.file_index].text);
            const auto& instances = context.files[id.file_index].function_arguments;
            if (const auto it = instances.find(id.index); it != instances.end()) result += instance_name(name, it->second);
            else result += name;
            result += '(';
            const std::size_t first = declaration.has_receiver() ? 1 : 0;
            for (auto i = first; i < fun->parameters.size(); ++i) {
                if (i != first) result += ", ";
                result += signature(fun->parameters[i]);
            }
            result += "): " + display_type(fun->return_type, declaration.return_type);
            if (declaration.contracts.accepts_all) result += " requires true";
            std::string result_bounds;
            std::string other_postconditions;
            auto append_condition = [&](const comparison_contract& condition, std::string_view text) {
                if (!condition.postcondition) {
                    result += condition.safety ? "\n    unsafe requires " : " requires ";
                    result += text;
                    return;
                }
                const auto compares_number = [](const contract_operand& left, const contract_operand& right) {
                    return std::holds_alternative<result_operand>(left) && std::holds_alternative<decimal_bound>(right);
                };
                if (!condition.when_result_true && !condition.guard &&
                    (compares_number(condition.left, condition.right) || compares_number(condition.right, condition.left))) {
                    result_bounds += result_bounds.empty() ? "\n    ensures " : " && ";
                    result_bounds += text;
                } else {
                    other_postconditions += "\n    ensures ";
                    other_postconditions += text;
                }
            };
            for (const auto& condition : declaration.contracts.conditions)
                append_condition(condition, condition.span.text(*files[id.file_index].text));
            std::optional<proof::report> hover;
            if (analyzed && format == signature_format::hover && !facts)
                facts = &hover.emplace(proof::analyze(context, id, proof::detail_level::hover));
            if (analyzed) {
                for (const auto& condition : facts ? facts->conditions : fun->inferred.conditions) {
                    if (omit_implicit_result_bound(context, *fun, declaration.contracts, condition)) continue;
                    append_condition(condition, describe_condition(context, id, condition));
                }
            }
            for (const auto& clause : declaration.contracts.ownership) {
                if (clause.parameter >= fun->parameters.size()) continue;
                const auto name = context[fun->parameters[clause.parameter]].name;
                const auto predicate = "__exclusive(" + name + ")";
                switch (clause.effect) {
                    case ownership_effect::require: result += " requires " + predicate; break;
                    case ownership_effect::unsafe_require: result += "\n    unsafe requires " + predicate; break;
                    case ownership_effect::acquire: other_postconditions += "\n    ensures " + predicate; break;
                    case ownership_effect::release: other_postconditions += "\n    ensures !" + predicate; break;
                }
            }
            if (analyzed)
                for (auto i : fun->inferred.owned_parameters)
                    result += "\n    unsafe requires __exclusive(" + context[fun->parameters[i]].name + ")";
            result += memory_requirements(context, *fun, declaration.contracts, analyzed);
            result += result_bounds;
            result += other_postconditions;
            if (analyzed) result += result_relations(context, *fun);
            if (facts && format == signature_format::hover) {
                for (const auto& fact : facts->ensures)
                    result += "\n    ensures " + fact;
            }
            if (!fun->is_noexcept()) {
                const bool multiline = format == signature_format::hover;
                result += multiline ? "\n    throws" : "  // throws ";
                for (const auto value : fun->exceptions) {
                    if (multiline) result += "\n        ";
                    else if (value != *fun->exceptions.begin()) result += ", ";
                    result += exception_name(context, value);
                }
            }
            return result;
        }
        if (const auto* param = std::get_if<parameter_symbol>(&item.value)) {
            const auto& declaration = context.function_syntax(param->function);
            const auto& fn = std::get<function_symbol>(context[param->function].value);
            const auto index = std::ranges::find(fn.parameters, id) - fn.parameters.begin();
            std::string default_value;
            if (std::cmp_less(index, declaration.parameters.size())) {
                if (const auto value = declaration.parameters[index].default_value) {
                    const auto span = context.files[id.file_index].syntax.tree[*value].span;
                    default_value = " = " + std::string(span.text(*files[id.file_index].text));
                }
            }
            if (!declaration.patterns.empty() || !declaration.machine_target.empty()) {
                const auto span = declaration.parameters[index].type;
                return item.name + ": " + std::string(span.text(*files[id.file_index].text)) + (declaration.parameters[index].pack ? "..." : "") + default_value;
            }
            const auto mode = param->borrow == borrow_kind::mut ? "mut " : param->borrow == borrow_kind::view ? "view " : "";
            auto name = item.name;
            if (declaration.template_origin && name.contains('$')) {
                const auto& original = context.files[id.file_index].syntax.tree[*declaration.template_origin];
                const auto& params = std::get<function_declaration>(original.value).parameters;
                name = std::string(item.name_span.text(*files[id.file_index].text)) + "[" +
                       std::to_string(index + 1 - params.size()) + "]";
            }
            const auto annotation = std::cmp_less(index, declaration.parameters.size())
                ? std::optional{ declaration.parameters[index].type } : std::nullopt;
            return (param->requires_constant ? "constexpr " : "") + name + ": " + mode + display_type(param->type, annotation) + default_value;
        }
        const auto& var = std::get<variable_symbol>(item.value);
        const auto& tree = context.files[id.file_index].syntax.tree;
        const auto& declaration = std::get<variable_declaration>(tree[var.declaration].value);
        if (declaration.requires_constant && var.type == type_symbol::register_value) return std::string(tree[var.declaration].span.text(*files[id.file_index].text));
        if (declaration.requires_constant && var.type == array_of(type_symbol::register_value)) return "val " + item.name + ": register[]";
        auto result = (declaration.requires_constant ? "constexpr val " : var.read_only ? "val " : "var ") + item.name;
        if (var.type) result += ": " + display_type(*var.type, declaration.type);
        return result;
    }

    json::object analysis::semantic_tokens(std::size_t index) const {
        json::array data;
        const auto& source = files[index];
        const auto& lexical = context.files[index].syntax.lexical;
        const auto& starts = lexical.line_starts;
        std::size_t line = 0;
        std::size_t previous = 0;
        auto emit = [&](std::size_t start, std::size_t end, token_type kind, int modifiers) {
            const auto last_line = line;
            while (line + 1 < starts.size() && starts[line + 1] <= start) {
                previous = starts[++line];
            }
            const auto column = source.utf16_offset(start);
            data.push_back(line - last_line);
            data.push_back(column - source.utf16_offset(previous));
            data.push_back(kind == comment ? source.utf16_offset(end) - column : end - start);
            data.push_back(static_cast<int>(kind));
            data.push_back(modifiers);
            previous = start;
        };

        // Editors can request single-line semantic tokens. Interleave comment
        // lines with the existing sorted name index, including unsaved text.
        auto next = lexical.comments.begin();
        auto emit_comments_before = [&](std::size_t offset) {
            while (next != lexical.comments.end() && next->offset < offset) {
                auto start = next->offset;
                const auto end = start + next->length;
                while (start < end) {
                    const auto text = std::string_view(*source.text).substr(start, end - start);
                    const auto length = std::min(text.size(), text.find_first_of("\r\n"));
                    if (length) emit(start, start + length, comment, 0);
                    start += length;
                    if (start < end && source.text->at(start) == '\r') ++start;
                    if (start < end && source.text->at(start) == '\n') ++start;
                }
                ++next;
            }
        };
        auto literal = source.numbers.begin();
        auto emit_literals_and_comments_before = [&](std::size_t offset) {
            while (literal != source.numbers.end() && literal->offset < offset) {
                emit_comments_before(literal->offset);
                emit(literal->offset, end_of(*literal), number, 0);
                ++literal;
            }
            emit_comments_before(offset);
        };
        for (const auto& name : source.names) {
            emit_literals_and_comments_before(name.span.offset);
            token_type kind = function;
            int modifiers = name.declaration ? declaration : 0;
            if (name.indirect_call) {
                kind = function;
            } else if (std::holds_alternative<closure_site>(name.target)) {
                kind = operator_token;
            } else if (const auto* layout = std::get_if<layout_site>(&name.target)) {
                kind = layout->node ? function : keyword;
            } else if (std::holds_alternative<const assembly_register*>(name.target)) {
                kind = variable;
            } else if (const auto* id = std::get_if<symbol_id>(&name.target)) {
                const auto& item = context[*id];
                kind = category(item);
                const auto* var = std::get_if<variable_symbol>(&item.value);
                const auto* param = std::get_if<parameter_symbol>(&item.value);
                if ((var && var->read_only) || (param && param->requires_constant)) modifiers |= read_only;
            } else if (const auto* type = std::get_if<type_symbol>(&name.target)) {
                kind = is_enum_type(*type) ? enum_name : type_name;
            } else if (const auto* local = std::get_if<binding_name>(&name.target)) {
                const auto& binding = files[local->file_index].locals.at(local->offset);
                kind = binding.kind == binding_kind::concept_name ? type_name :
                    binding.kind == binding_kind::type ? type_parameter :
                    binding.kind == binding_kind::value || binding.kind == binding_kind::closure_parameter ? parameter_name : variable;
                if (binding.read_only && kind != type_parameter) modifiers |= read_only;
            } else if (const auto* field = std::get_if<field_name>(&name.target)) {
                kind = property;
                const auto& record = std::get<native_type_declaration>(definition(field->owner).value);
                if (record.fields->at(field->ordinal).access == field_access::val) modifiers |= read_only;
            } else if (std::holds_alternative<template_source>(name.target) || std::holds_alternative<scalar_name>(name.target)) {
                kind = type_name;
            } else if (const auto* machine = std::get_if<machine_name>(&name.target)) {
                if (machine->kind == machine_kind::architecture) kind = type_name;
                if (machine->kind == machine_kind::address_space) {
                    kind = property;
                    modifiers |= read_only;
                }
            } else if (std::holds_alternative<contract_parameter>(name.target)) {
                kind = parameter_name;
                modifiers |= read_only;
            } else if (std::holds_alternative<enum_member>(name.target)) {
                kind = enumerator;
                modifiers |= read_only;
            } else if (const auto* field = std::get_if<record_member>(&name.target)) {
                if (!field->index) continue;
                kind = property;
                if (context.record(field->type).syntax.fields.at(*field->index).read_only) modifiers |= read_only;
            } else if (const auto* access = std::get_if<member_access>(&name.target)) {
                if (!access->member) continue;
                kind = access->member->method() ? function : property;
                if (kind == property) modifiers |= read_only;
            } else if (const auto* part = std::get_if<target_access>(&name.target)) {
                if (*part == target_access::incomplete) continue;
                if (*part == target_access::receiver) {
                    kind = variable;
                    modifiers |= read_only;
                }
            }
            emit(name.span.offset, end_of(name.span), kind, modifiers);
        }
        emit_literals_and_comments_before(source.text->size());
        return { { "data", std::move(data) } };
    }

    json::array analysis::symbols(std::size_t index) const {
        const auto& unit = context.files[index];
        json::array result;
        for (const auto& decl : unit.syntax.tree.concepts) {
            if (!decl.name.length || !files[index].locals.contains(decl.name.offset)) continue;
            const auto& binding = files[index].locals.at(decl.name.offset);
            result.push_back(json::object{ { "name", decl.name.text(*files[index].text) }, { "kind", 11 },
                { "detail", binding.detail }, { "range", range(index, binding.scope) },
                { "selectionRange", range(index, decl.name) } });
        }
        auto machine_symbol = [&](const auto& decl, int kind) {
            return json::object{
                { "name", decl.id.text }, { "kind", kind }, { "detail", machine_signature(decl.span.text(*files[index].text)) },
                { "range", range(index, decl.span) }, { "selectionRange", range(index, decl.id.span) }
            };
        };
        for (const auto& arch : unit.syntax.machines.architectures) {
            auto item = machine_symbol(arch, 2);
            json::array members;
            for (const auto& record : arch.records) {
                if (record.id.text.empty()) continue;
                auto structure = machine_symbol(record, 23);
                json::array fields;
                for (const auto& field : record.fields) fields.push_back(machine_symbol(field, 8));
                structure["children"] = std::move(fields);
                members.push_back(std::move(structure));
            }
            for (const auto& hook : arch.hooks) members.push_back(machine_symbol(hook, 6));
            if (!members.empty()) item["children"] = std::move(members);
            result.push_back(std::move(item));
        }
        for (const auto& ins : unit.syntax.machines.instructions) result.push_back(machine_symbol(ins, 12));
        for (const auto node : std::get<compilation_unit>(unit.syntax.tree[unit.syntax.tree.root].value).members) {
            if (const auto* decl = std::get_if<scalar_declaration>(&unit.syntax.tree[node].value)) {
                result.push_back(json::object{
                    { "name", decl->name.text(*files[index].text) }, { "kind", 26 },
                    { "detail", decl->base.text(*files[index].text) },
                    { "range", range(index, unit.syntax.tree[node].span) },
                    { "selectionRange", range(index, decl->name) }
                });
                continue;
            }
            if (const auto* decl = std::get_if<native_type_declaration>(&unit.syntax.tree[node].value)) {
                const std::string_view source = *files[index].text;
                json::object item{
                    { "name", decl->name.text(source) }, { "kind", decl->is_class ? 5 : 23 },
                    { "range", range(index, unit.syntax.tree[node].span) },
                    { "selectionRange", range(index, decl->name) }
                };
                if (!decl->patterns.empty()) item["detail"] = template_header({ index, node.index });
                else if (decl->is_union || decl->alignment || decl->packing) item["detail"] = machine_signature(unit.syntax.tree[node].span.text(source));
                if (decl->fields) {
                    json::array fields;
                    for (const auto& field : *decl->fields) {
                        if (!field.name.length) continue;
                        fields.push_back(json::object{
                            { "name", field.name.text(source) }, { "kind", 8 }, { "detail", field.type.text(source) },
                            { "range", range(index, field.name) }, { "selectionRange", range(index, field.name) }
                        });
                    }
                    item["children"] = std::move(fields);
                }
                result.push_back(std::move(item));
                continue;
            }
            if (const auto* decl = std::get_if<enum_declaration>(&unit.syntax.tree[node].value)) {
                result.push_back(json::object{
                    { "name", decl->name.text(*files[index].text) }, { "kind", 10 },
                    { "range", range(index, unit.syntax.tree[node].span) },
                    { "selectionRange", range(index, decl->name) }
                });
                continue;
            }
            if (const auto* fn = std::get_if<function_declaration>(&unit.syntax.tree[node].value); fn && (fn->template_origin || !fn->machine_target.empty())) continue;
            const auto id = unit.symbol_for(node);
            if (!id) continue;
            const auto& item = context[*id];
            if (const auto* fn = std::get_if<function_symbol>(&item.value); fn && fn->default_inputs) continue;
            const auto* var = std::get_if<variable_symbol>(&item.value);
            const int kind = var ? (var->read_only ? 14 : 13) : 12; // Constant, Variable, Function
            auto label = item.name.substr(0, item.name.find('$'));
            if (const auto* fn = std::get_if<function_declaration>(&unit.syntax.tree[node].value); fn && fn->owner.length)
                label = std::string(fn->owner.text(*files[index].text)) + "." + std::string(fn->name.text(*files[index].text));
            result.push_back(json::object{
                { "name", label }, { "detail", signature(*id) }, { "kind", kind },
                { "range", range(index, unit.syntax.tree[node].span) },
                { "selectionRange", range(index, item.name_span) }
            });
        }
        return result;
    }

    json::array analysis::member_completions(std::size_t index, type_symbol receiver, std::optional<std::size_t> scalar) const {
        auto result = declared_members(receiver);
        const auto& defaults = context.files[index].interface_methods;
        if (const auto it = defaults.find(receiver); it != defaults.end()) {
            for (const auto id : it->second) {
                const auto& fn = context.function_syntax(id);
                const auto name = fn.name.text(*files[id.file_index].text);
                if (std::ranges::any_of(result, [&](const auto& item) { return item.at("label").as_string() == name; })) continue;
                result.push_back(json::object{ { "label", name }, { "kind", 2 }, { "detail", signature(id) } });
            }
        }
        const auto& scope = context.files[index].scope;
        const auto insertion = import_point(index);
        const auto declared = result.size();
        for (const auto& [key, id] : context.functions) {
            const auto& fn = context.function_syntax(id);
            if (!fn.extension || fn.template_origin || std::get<function_symbol>(context[id].value).default_inputs) continue;
            const auto name = fn.name.text(*files[id.file_index].text);
            if (std::ranges::any_of(std::span(result.data(), declared), [&](const auto& item) {
                return item.at("label").as_string() == name && item.at("kind").template to_number<int>() == 2;
            })) continue;
            bool ambiguous = false;
            const auto target = context.lookup_extension(scope, receiver, scalar, name, ambiguous);
            if (ambiguous || (target && *target != id)) continue;
            json::object item{ { "label", name }, { "kind", 2 } };
            if (!target) {
                const auto& space = context.files[id.file_index].scope.name;
                if (fn.contracts.file_private || space.empty() || space == scope.name || std::ranges::contains(scope.imports, space)) continue;
                auto candidate = scope;
                candidate.imports.push_back(space);
                if (context.lookup_extension(candidate, receiver, scalar, name, ambiguous) != id || ambiguous) continue;
                insertion.attach(item, space);
            }
            item["detail"] = signature(id);
            result.push_back(std::move(item));
        }
        return result;
    }

    void analysis::suggest_methods(json::array& result, std::string_view owner, bool is_static) const {
        const auto prefix = method_key(owner, {});
        for (const auto& [key, id] : context.functions) {
            if (!key.starts_with(prefix) || std::get<function_symbol>(context[id].value).default_inputs) continue;
            const auto& method = context.function_syntax(id);
            if (!method.owner.length || method.template_origin || method.is_static != is_static) continue;
            result.push_back(json::object{ { "label", key.substr(prefix.size()) }, { "kind", 2 }, { "detail", signature(id) } });
        }
    }

    json::array analysis::declared_members(type_symbol receiver) const {
        json::array result;
        const auto element = context.declarations.vector_element(receiver);
        if (element != type_symbol::error) {
            const auto type = context.declarations.spelling(element);
            auto method = [&](std::string_view name, std::string detail) {
                result.push_back(json::object{ { "label", name }, { "kind", 2 }, { "detail", std::move(detail) } });
            };
            method("size", "size(): usize");
            method("capacity", "capacity(): usize");
            method("reserve", "reserve(count: usize)");
            method("push_back", "push_back(value: " + type + ")");
            method("pop_back", "pop_back(): " + type);
            method("clear", "clear()");
        }
        if (is_struct_pointer(receiver)) receiver = pointee(receiver);
        if (is_struct_type(receiver) || is_class_type(receiver)) {
            for (const auto& [name, type] : context.declarations.native_definition(receiver).fields) {
                json::object item{ { "label", name }, { "kind", 5 }, { "detail", context.declarations.spelling(type) } };
                describe_callback(item, type);
                result.push_back(std::move(item));
            }
            const auto& record = context.declarations.native_definition(receiver);
            suggest_methods(result, record.name, false);
            if (record.span_pointer != type_symbol::error)
                result.push_back(json::object{ { "label", "subspan" }, { "kind", 2 }, { "detail", "subspan(offset: usize, count: usize): " + record.name } });
            return result;
        }
        if (is_machine_record(receiver)) {
            const auto& record = context.record(receiver);
            for (const auto& member : record.syntax.fields) {
                const auto detail = member.span.text(*files[record.file_index].text);
                json::object item{ { "label", member.id.text }, { "kind", 5 }, { "detail", detail } };
                auto docs = documentation(record.file_index, member.span);
                if (!docs.empty()) item["documentation"] = json::object{ { "kind", "markdown" }, { "value", std::move(docs) } };
                result.push_back(std::move(item));
            }
            return result;
        }
        for (const auto& member : builtin_members(receiver)) {
            json::object item{
                { "label", member.name }, { "kind", member.method() ? 2 : 10 }, { "detail", member.signature() },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", member.description } } }
            };
            if (member.method()) item["labelDetails"] = json::object{ { "detail", member.parameters } };
            result.push_back(std::move(item));
        }
        return result;
    }

    json::value analysis::completions(std::size_t index, std::size_t byte, std::string_view trigger) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        const std::string_view text = *files[index].text;
        json::array result;

        const auto& comments = unit.syntax.lexical.comments;
        const auto next = std::ranges::lower_bound(comments, byte, {}, &comment_span::offset);
        if (next != comments.begin()) {
            const auto& comment = *std::prev(next);
            const auto end = comment.offset + comment.length;
            if (byte < end || (byte == end && !text.substr(comment.offset, comment.length).ends_with("*/"))) return result;
        }

        // Reuse the lexer for the current line so escaped quotes behave the
        // same while typing as they do in a complete source file.
        const auto prefix = text.substr(0, byte);
        const auto start = prefix.find_last_of("\r\n") + 1;
        const auto line = prefix.substr(start);
        const auto word = line.substr(line.find_last_not_of(identifier_characters) + 1);
        const auto first = line.find_first_not_of(" \t", line.rfind(';') + 1);
        const auto header = first == line.npos ? std::string_view{} : line.substr(first);
        const bool importing = header.starts_with("import ") || header.starts_with("import\t");
        const bool model = (header.starts_with("architecture ") || header.starts_with("architecture\t")) && header.contains(':') && !header.contains('{');
        auto statement = header.substr(header.find_last_of("{}") + 1);
        statement.remove_prefix(std::min(statement.size(), statement.find_first_not_of(" \t")));
        const bool overriding = (statement.starts_with("override ") || statement.starts_with("final override ")) && !statement.contains('(');
        const bool address_space = statement.starts_with("address_space ") || statement.starts_with("address_space\t");
        const auto& arguments = unit.syntax.machines.write_arguments;
        const auto argument = std::ranges::find_if(arguments, [&](source_span span) { return span.offset <= byte && byte <= end_of(span); });
        const bool in_mode = argument != arguments.end();
        const auto before_word = prefix.substr(0, byte - word.size());
        const auto separator = before_word.find_last_not_of(" \t\r\n");
        const bool after_colon = separator != prefix.npos && prefix[separator] == ':' && !unit.syntax.machines.architectures.empty();
        const auto call = files[index].call_at(separator);
        const auto tokens = lex({ start, line });
        if (std::visit([](const auto& columns) {
            if (columns.kinds.empty()) return false;
            const auto last = columns.kinds.back();
            return last == token_kind::unterminated_string || last == token_kind::unterminated_character;
        }, tokens)) return result;

        const auto position = in_mode || importing ? instruction_position::outside : suggest_instruction_syntax(result, index, before_word);
        if (position == instruction_position::argument) return result;
        const bool layout_query = prefix.contains("offsetof") || prefix.contains("alignof") || prefix.contains("sizeof");
        const auto active = !importing && !in_mode && (prefix.contains('<') || layout_query) ? arguments_at(index, byte) : std::nullopt;
        if (active && active->layout && active->layout->name == "offsetof" && active->position) {
            if (active->position != 1 || before_word.size() < active->name_offset) return result;
            return offset_fields(index, before_word.substr(active->name_offset));
        }
        if (auto members = suggest_fields(index, before_word)) return std::move(*members);
        const bool in_callback_type = std::ranges::any_of(tree.function_types, [&](const auto& fn) {
            return byte > fn.span.offset && (byte <= end_of(fn.span) ||
                (!fn.result.length && prefix.find_first_not_of(" \t\r\n", end_of(fn.span)) == prefix.npos));
        });
        const bool layout_operand = active && active->layout && active->position == 0 && active->layout->name != "alignas" && active->layout->name != "pack";
        const bool type_operand = in_callback_type || layout_operand;
        const bool in_template = active && active->template_arguments;
        std::optional<instruction_slot> slot;
        if (!type_operand && !in_template && !importing && !in_mode && position == instruction_position::outside && statement.contains('('))
            slot = suggest_operands(result, index, byte, statement, word);
        if ((trigger == "," || trigger == "<") && !in_template && !type_operand) return result;
        const auto* arrow = separator != prefix.npos && prefix[separator] == '>' ? files[index].name_at(separator) : nullptr;
        const bool after_lambda = arrow && std::holds_alternative<closure_site>(arrow->target);
        if (trigger == " " && !slot && !in_template && !type_operand && !importing && !model && !overriding && !address_space && !in_mode && call == call_context::ordinary && !after_colon && !after_lambda) return result;
        if (trigger == "(" && !slot && !type_operand && !in_mode && header != "instruction(" && call == call_context::ordinary) return result;

        const auto& declarations = context.declarations;
        auto integer_limits = [&](type_symbol type) {
            json::array items;
            for (const auto& member : integer_type_members()) {
                items.push_back(json::object{
                    { "label", member.name }, { "kind", 21 }, { "detail", integer_member_signature(type, member.name) },
                    { "documentation", json::object{ { "kind", "markdown" }, { "value", member.description } } }
                });
            }
            return items;
        };
        if (const auto* name = files[index].name_at(byte)) {
            if (const auto* field = std::get_if<record_member>(&name->target); field && !name->declaration) return member_completions(index, field->type);
            if (const auto* part = std::get_if<target_access>(&name->target); part && *part != target_access::receiver) {
                result.push_back(json::object{
                    { "label", "supports" }, { "kind", 2 }, { "detail", supports_signature },
                    { "documentation", json::object{ { "kind", "markdown" }, { "value", supports_description } } }
                });
                return result;
            }
            if (const auto* access = std::get_if<member_access>(&name->target)) {
                if (is_integer(access->receiver)) return integer_limits(access->receiver);
                return member_completions(index, access->receiver);
            }
        }
        if (model) {
            for (const auto& file : context.files) {
                for (const auto& candidate : file.syntax.machines.architectures) {
                    if (candidate.id.span.offset < byte && byte <= end_of(candidate.span) && &file == &unit) continue;
                    result.push_back(json::object{ { "label", candidate.id.text }, { "kind", 7 } });
                }
            }
            return result;
        }
        if (importing) {
            // Replace only the current segment. VS Code filters against the
            // text inside this range, which excludes any already typed dots.
            const auto path = header.substr(6);
            const auto segment = path.find_last_of(" \t.") + 1;
            const auto parent = path_name(path.substr(0, segment));
            if (!parent.empty() && !parent.ends_with('.')) return result;
            const auto offset = byte - (path.size() - segment);
            const auto suffix = text.substr(byte).find_first_not_of(identifier_characters);
            const auto end = suffix == text.npos ? text.size() : byte + suffix;
            const auto replacement = range(index, { offset, end - offset });
            const auto current = parent + std::string(text.substr(offset, end - offset));
            for (const auto& space : declarations.namespaces) {
                if (!space.starts_with(parent) || space == unit.scope.name) continue;
                if (space != current && std::ranges::contains(unit.scope.imports, space)) continue;
                const auto tail = std::string_view(space).substr(parent.size());
                if (tail.empty()) continue;
                json::object edit{ { "range", replacement }, { "newText", tail } };
                result.push_back(json::object{
                    { "label", space }, { "filterText", tail }, { "kind", 9 }, { "textEdit", std::move(edit) }
                });
            }
            return result;
        }
        if (header.starts_with("instruction(") && !header.contains(')')) {
            for (const auto& file : context.files) {
                for (const auto& arch : file.syntax.machines.architectures) {
                    if (std::ranges::any_of(arch.hooks, [](const auto& h) { return !h.code.function; })) continue;
                    result.push_back(json::object{ { "label", arch.id.text }, { "kind", 9 } });
                }
            }
            return result;
        }
        const auto* machine_body = machine_body_at(unit.syntax, text, byte);
        const bool selecting = machine_body && machine_body->selects_instructions();
        std::string_view features;
        if (machine_body) {
            const auto type = machine::cpu_feature_type(context, machine_body->machine_target);
            if (is_enum_type(type)) features = declarations.definition(type).name;
        }
        for (const auto& arch : unit.syntax.machines.architectures) {
            if (in_mode || call == call_context::feature_query) break;
            if (byte < arch.span.offset || byte > end_of(arch.span) || (arch.complete && byte == end_of(arch.span))) continue;
            const auto bases = lineage(arch.id.text);
            if (call == call_context::register_request) {
                suggest_storage(result, bases, storage_context::register_request);
                return result;
            }
            for (const auto& structure : arch.records) {
                if (structure.id.text.empty() || byte <= end_of(structure.id.span) || byte >= end_of(structure.span)) continue;
                if (!after_colon) {
                    for (const auto* keyword : { "val", "var" }) result.push_back(json::object{ { "label", keyword }, { "kind", 14 } });
                    return result;
                }
                suggest_storage(result, bases, storage_context::parameter_type);
                for (const auto& type : builtin_types) {
                    if (type.type != type_symbol::void_type) result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
                }
                for (const auto* type : { "bitint", "ubitint" }) result.push_back(json::object{ { "label", type }, { "kind", 7 } });
                return result;
            }
            const bool stack = uses_operand_stack(bases);
            if (!stack && after_colon && !machine_body && (statement.starts_with("register ") || statement.starts_with("register(") || statement.starts_with("register\t"))) {
                for (const auto& type : builtin_types) {
                    if (is_unsigned_integer(type.type)) result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
                }
                result.push_back(json::object{ { "label", "ubitint" }, { "kind", 7 }, { "detail", "ubitint(N)" } });
                for (const auto* form : { "scalable", "matrix" }) {
                    result.push_back(json::object{ { "label", form }, { "kind", 7 }, { "detail", std::string(form) + "(bits)" } });
                }
                return result;
            }
            if (address_space && !machine_body) {
                const auto space = statement.substr(statement.find_first_of(" \t"));
                const auto colon = space.find(':');
                if (colon == space.npos) {
                    for (const std::string_view id : { "program", "data", "stack" }) {
                        if (stack && id == "stack") continue;
                        if (std::ranges::any_of(arch.spaces, [&](const auto& entry) { return entry.id.text == id && entry.id.span.offset != byte - word.size(); })) continue;
                        result.push_back(json::object{ { "label", id }, { "kind", 10 }, { "detail", address_space_description(id) } });
                    }
                    return result;
                }
                const auto id = path_name(space.substr(0, colon));
                const auto limit = id == "program" ? 32u : 64u;
                for (const auto& type : builtin_types) {
                    if (!is_unsigned_integer(type.type) || integer_width(type.type) > limit) continue;
                    result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
                }
                result.push_back(json::object{ { "label", "ubitint" }, { "kind", 7 }, { "detail", "ubitint(N)" } });
                return result;
            }
            if (after_colon && in_member_signature(arch, tree, prefix.substr(0, separator))) {
                result.clear();
                suggest_records(result, arch.id.text);
                if (!stack) {
                    result.push_back(json::object{ { "label", "operand" }, { "kind", 7 } });
                    suggest_storage(result, bases, storage_context::parameter_type);
                }
                result.push_back(json::object{ { "label", stack ? "local_slot" : "stack_slot" }, { "kind", 7 } });
                for (const auto& type : builtin_types) {
                    if (type.type != type_symbol::void_type) result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
                }
                return result;
            }
            suggest_hooks(result, bases, machine_body);
            if (overriding) return result;
            for (std::size_t i = 0; i < context.files.size(); ++i) {
                for (const auto& ins : context.files[i].syntax.machines.instructions) {
                    if (!std::ranges::any_of(bases, [&](const auto& entry) { return entry.syntax->id.text == ins.target.text; })) continue;
                    if (!selecting && std::ranges::any_of(ins.operands, [](const auto& p) { return p.direction == machine::access::temporary; })) continue;
                    std::string parameters = "(";
                    for (const auto& operand : ins.operands) {
                        if (operand.direction == machine::access::temporary) continue;
                        if (parameters.size() > 1) parameters += ", ";
                        parameters += operand.type.span.text(*files[i].text);
                    }
                    parameters += ")";
                    result.push_back(json::object{
                        { "label", ins.id.text }, { "kind", 3 }, { "labelDetails", json::object{ { "detail", parameters } } },
                        { "detail", "instruction(" + ins.target.text + ") " + ins.id.text + parameters }
                    });
                }
            }
            if (machine_body) {
                if (selecting && after_colon) result.push_back(json::object{ { "label", "operand" }, { "kind", 7 } });
                break;
            }
            auto keyword = [&](const char* label) { result.push_back(json::object{ { "label", label }, { "kind", 14 } }); };
            keyword("address_space");
            keyword("struct");
            keyword("fun");
            keyword("override");
            keyword("consteval");
            keyword("final");
            if (stack) {
                keyword("operand_stack");
                keyword("local_slots");
            } else {
                keyword("register");
                keyword("val");
                if (header.starts_with("val ") && header.contains(':') && !header.contains('=')) {
                    return json::array{ json::object{ { "label", "register[]" }, { "kind", 7 } } };
                }
                suggest_storage(result, bases, storage_context::declaration);
            }
            return result;
        }
        if (word.starts_with("__") && statement != word) return instruction_completions(index, byte, word, false);
        if (machine_body && call != call_context::feature_query) suggest_records(result, machine_body->machine_target);

        const auto insertion = import_point(index);
        // An empty namespace means the name is already visible. Reject a
        // candidate if importing it would leave the short name ambiguous.
        auto import_for = [&](const auto& entries, std::string_view path) -> std::optional<std::string_view> {
            bool ambiguous = false;
            const auto found = unit.scope.lookup(entries, short_name(path), ambiguous);
            if (ambiguous || (found != entries.end() && found->first != path)) return {};
            if (found != entries.end()) return std::string_view{};
            const auto dot = path.rfind('.');
            if (dot == path.npos) return {};
            return path.substr(0, dot);
        };
        auto suggestion = [&](const auto& entries, std::string_view path, int kind, std::string_view detail) -> std::optional<json::object> {
            const auto space = import_for(entries, path);
            if (!space) return {};
            json::object item{ { "label", short_name(path) }, { "kind", kind }, { "detail", detail } };
            if (!space->empty()) insertion.attach(item, *space);
            return item;
        };
        auto suggest = [&](const auto& entries, std::string_view path, int kind, std::string_view detail) {
            if (auto item = suggestion(entries, path, kind, detail)) result.push_back(std::move(*item));
        };

        auto suggest_members = [&](type_symbol type, std::string_view space = {}) {
            if (!is_enum_type(type)) return;
            const auto& entry = declarations.definition(type);
            const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
            const auto& decl = std::get<enum_declaration>(node.value);
            for (std::size_t i = 0; i < entry.members.size(); ++i) {
                json::object item{ { "label", entry.members[i] }, { "kind", 20 }, { "detail", entry.name } };
                auto docs = documentation(entry.file_index, decl.members[i]);
                if (!docs.empty()) item["documentation"] = json::object{ { "kind", "markdown" }, { "value", std::move(docs) } };
                if (!space.empty()) insertion.attach(item, space);
                result.push_back(std::move(item));
            }
        };
        if (call == call_context::feature_query) {
            if (!features.empty()) suggest(declarations.types, features, 13, features);
            return result;
        }
        if (in_mode) {
            const auto path = machine::write_mode_type;
            const auto mode = declarations.types.find(path);
            const auto typed = path_name(prefix.substr(argument->offset));
            if (mode != declarations.types.end() && typed.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") == typed.npos) {
                const auto dot = typed.rfind('.');
                if (dot == typed.npos) {
                    suggest(declarations.types, path, 13, path);
                    return result;
                }
                const auto qualifier = typed.substr(0, dot);
                if (qualifier == short_name(path)) {
                    result.clear();
                    if (const auto space = import_for(declarations.types, path)) suggest_members(mode->second, *space);
                    return result;
                }
                result.clear();
            }
        }
        const auto value_type = in_template ? template_value_type(*active) : std::nullopt;
        suggest_parameters(result, index, byte, in_template ? std::optional<bool>{ !value_type } : std::nullopt);
        if (separator != prefix.npos && prefix[separator] == ':' && header.contains('<') &&
            (header.contains("fun ") || header.starts_with("class ") || header.starts_with("struct ")) &&
            !header.contains('>')) {
            result.push_back(json::object{ { "label", "auto" }, { "kind", 14 }, { "detail", "Infer the value parameter type" } });
        }
        if (value_type) {
            if (is_enum_type(*value_type)) {
                const auto& entry = declarations.definition(*value_type);
                const bool qualified = separator != prefix.npos && prefix[separator] == '.';
                for (const auto& member : entry.members) {
                    auto label = qualified ? member : std::string(short_name(entry.name)) + "." + member;
                    result.push_back(json::object{ { "label", label }, { "kind", 20 }, { "detail", entry.name } });
                }
                if (qualified) return result;
            }
            if (*value_type == type_symbol::boolean || *value_type == type_symbol::error) {
                for (const auto flag : { "true", "false" }) result.push_back(json::object{ { "label", flag }, { "kind", 12 } });
            }
            if (is_pointer(*value_type) || *value_type == type_symbol::error)
                result.push_back(json::object{ { "label", "nullptr" }, { "kind", 12 } });
        } else {
            for (const auto name : { "bitint", "ubitint" }) {
                result.push_back(json::object{ { "label", name }, { "kind", 7 }, { "detail", std::string(name) + "(N)" } });
            }
            for (const auto& type : builtin_types) {
                result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
            }
            for (const auto& entry : declarations.scalars) {
                if (is_function_pointer(entry.base)) {
                    const auto detail = "using " + std::string(short_name(entry.name)) + " = " + declarations.spelling(entry.base);
                    suggest(declarations.types, entry.name, 7, detail);
                } else if (!is_native_type(entry.base)) suggest(declarations.types, entry.name, 7, entry.name);
            }
            for (const auto& [path, type] : declarations.types) {
                if (is_native_type(type)) suggest(declarations.types, path, is_class_type(type) ? 7 : 22, path);
            }
            for (const auto& [path, id] : concept_names) {
                const auto& locals = files[id.file_index].locals;
                if (const auto it = locals.find(id.offset); it != locals.end())
                    suggest(concept_names, path, 8, it->second.detail);
            }
            for (const auto& [path, source] : record_templates) {
                const auto& record = std::get<native_type_declaration>(definition(source).value);
                suggest(record_templates, path, record.is_class ? 7 : 22, template_header(source));
            }
            for (const auto& entry : declarations.enums) {
                if (machine_body && short_name(entry.name) == "cpu_feature" && entry.name != features) continue;
                suggest(declarations.types, entry.name, 13, entry.name);
            }
        }
        auto suggest_enum_members = [&](std::string_view path) {
            const auto found = declarations.types.find(path);
            if (found == declarations.types.end()) return;
            if (const auto space = import_for(declarations.types, path)) suggest_members(found->second, *space);
        };
        auto suggest_namespace = [&](const std::string& qualifier, bool calls_only) {
            const bool absolute = declarations.namespaces.contains(qualifier);
            bool ambiguous = false;
            const auto space = absolute ? std::string_view(qualifier) : unit.scope.imported_namespace(qualifier, ambiguous);
            if (space.empty() && (ambiguous || qualifier.empty() || qualifier.contains('.'))) return;
            const auto owner = std::string(space) + ".";
            auto belongs = [&](std::string_view path) {
                return path.starts_with(owner) && path.size() == owner.size() + short_name(path).size();
            };
            for (const auto& [path, id] : context.functions) {
                const auto& fn = context.function_syntax(id);
                if (fn.is_lambda || fn.owner.length || fn.template_origin || std::get<function_symbol>(context[id].value).default_inputs || (fn.contracts.file_private && id.file_index != index)) continue;
                const auto name = std::string_view(path).substr(0, path.find('$'));
                const auto owner_end = name.rfind('.');
                if (owner_end == name.npos) continue;
                const auto module = name.substr(0, owner_end);
                if (space.empty()) {
                    if (short_name(module) != qualifier || module == unit.scope.name) continue;
                } else if (module != space) continue;
                json::object item{ { "label", short_name(name) }, { "kind", 3 }, { "detail", signature(id) } };
                if (!absolute) {
                    auto scope = unit.scope;
                    if (space.empty()) {
                        scope.imports.emplace_back(module);
                        insertion.attach(item, module);
                    }
                    bool conflict = false;
                    const auto selected = context.lookup_call(scope, qualify(qualifier, short_name(name)), conflict);
                    if (conflict || selected == context.functions.end() || selected->second != id) continue;
                }
                result.push_back(std::move(item));
            }
            if (!absolute) return;
            auto add = [&](std::string_view path, int kind) {
                if (belongs(path)) result.push_back(json::object{ { "label", short_name(path) }, { "kind", kind }, { "detail", path } });
            };
            for (const auto& entry : declarations.scalars) {
                if (is_native_type(entry.base)) continue;
                const auto& target = entry.alias_of ? declarations.scalars[*entry.alias_of] : entry;
                if (!calls_only || target.distinct()) add(entry.name, 7);
            }
            for (const auto& [path, type] : declarations.types)
                if (is_struct_type(type) || is_class_type(type) || (!calls_only && is_opaque_type(type)))
                    add(path, is_class_type(type) ? 7 : 22);
            for (const auto& [path, source] : record_templates) {
                if (!belongs(path)) continue;
                const auto& record = std::get<native_type_declaration>(definition(source).value);
                result.push_back(json::object{ { "label", short_name(path) }, { "kind", record.is_class ? 7 : 22 },
                                               { "detail", template_header(source) } });
            }
            if (!calls_only) for (const auto& entry : declarations.enums) add(entry.name, 13);
            if (machine_body || position != instruction_position::outside) return;
            for (const auto& [path, forms] : context.instructions) {
                if (!belongs(path) || context.functions.contains(path)) continue;
                const json::object item{ { "label", short_name(path) }, { "kind", 3 } };
                for (const auto form : forms) suggest_instruction_calls(result, form, item);
            }
        };
        auto suggest_static = [&](std::string_view qualifier) {
            bool ambiguous = false;
            const auto type = declarations.resolve(unit.scope, qualifier, ambiguous);
            if (is_struct_type(type) || is_class_type(type))
                suggest_methods(result, declarations.native_definition(type).name, true);
            else if (const auto it = unit.scope.lookup(record_templates, qualifier, ambiguous); it != record_templates.end())
                suggest_methods(result, it->first, true);
        };
        auto suggest_unimported_members = [&](std::string_view qualifier, bool calls_only) {
            if (qualifier.empty() || qualifier.contains('.') || declarations.namespaces.contains(qualifier)) return;
            auto methods = [&](const auto& entries, std::string_view path) {
                const auto space = import_for(entries, path);
                if (!space || space->empty()) return;
                const auto first = result.size();
                suggest_methods(result, path, true);
                for (auto i = first; i < result.size(); ++i) insertion.attach(result[i].as_object(), *space);
            };
            for (const auto& [path, type] : declarations.types) {
                if (short_name(path) != qualifier) continue;
                if (!calls_only && is_enum_type(type)) suggest_enum_members(path);
                if (is_struct_type(type) || is_class_type(type)) methods(declarations.types, path);
            }
            for (const auto& [path, source] : record_templates) {
                if (short_name(path) == qualifier) methods(record_templates, path);
            }
        };
        if ((type_operand || in_template) && !value_type && (separator == prefix.npos || prefix[separator] != '.')) {
            if (layout_operand && active->layout->name == "offsetof") {
                result.clear();
                for (const auto& [name, type] : declarations.types) {
                    if (is_struct_type(type)) suggest(declarations.types, name, 22, name);
                }
            }
            return result;
        }
        for (const auto& syntax : tree.nodes) {
            // Once '(' is present the parser stores the whole path on the call.
            if (const auto* callee = std::get_if<call_expression>(&syntax.value)) {
                if (byte <= callee->name.offset || byte > end_of(callee->name)) continue;
                const auto path = callee->name.text(text);
                const auto dot = path.rfind('.');
                if (dot == path.npos || byte <= callee->name.offset + dot) continue;
                const auto qualifier = path_name(path.substr(0, dot));
                result.clear();
                suggest_namespace(qualifier, true);
                suggest_static(qualifier);
                suggest_unimported_members(qualifier, true);
                return result;
            }
            if (const auto* name = std::get_if<qualified_name_expression>(&syntax.value)) {
                if (byte <= name->dot_offset || byte > end_of(name->member)) continue;
                result.clear();
                if (machine_body && byte < name->member.offset) {
                    if (const auto* next = files[index].name_at(name->member.offset)) {
                        if (const auto* field = std::get_if<record_member>(&next->target)) return member_completions(index, field->type);
                        if (const auto* access = std::get_if<member_access>(&next->target)) return member_completions(index, access->receiver);
                    }
                }
                const auto qualifier = path_name(name->qualifier.text(text));
                if (machine_body && qualifier == "cpu_feature") {
                    if (!features.empty()) suggest_enum_members(features);
                    return result;
                }
                bool ambiguous = false;
                const auto type = declarations.resolve(unit.scope, qualifier, ambiguous);
                if (integer_limit(type, "min_value") && !declarations.scalar(unit.scope, qualifier)) return integer_limits(type);
                if (is_enum_type(type)) {
                    suggest_members(type);
                } else if (selecting && !ambiguous && qualifier == short_name(machine::operation_type)) {
                    suggest_enum_members(machine::operation_type);
                } else if (!ambiguous) {
                    suggest_namespace(qualifier, false);
                    suggest_static(qualifier);
                    if (type == type_symbol::error) suggest_unimported_members(qualifier, false);
                }
                return result;
            }
            auto in_type = [&](source_span span) { return !value_type && span.offset <= byte && byte <= end_of(span); };
            if (const auto* fun = std::get_if<function_declaration>(&syntax.value)) {
                if (fun->return_type && in_type(*fun->return_type)) return result;
                for (const auto& param : fun->parameters) {
                    if (param.type.length && in_type(param.type)) return result;
                }
            } else if (const auto* var = std::get_if<variable_declaration>(&syntax.value)) {
                if (var->type && in_type(*var->type)) return result;
            } else if (const auto* alias = std::get_if<scalar_declaration>(&syntax.value)) {
                if (in_type(alias->base)) return result;
            } else if (const auto* record = std::get_if<native_type_declaration>(&syntax.value); record && record->fields) {
                for (const auto& field : *record->fields) if (in_type(field.type)) return result;
            }
        }

        if (!value_type) {
            for (const auto keyword : { "namespace", "import", "architecture", "instruction", "enum", "struct", "class", "public", "private", "fun", "static", "unsafe", "view", "mut", "const", "volatile", "nullptr", "pure", "constant_time", "noalloc", "isolated", "noreturn", "nodiscard", "discard", "distinct", "using", "concept", "interface", "type", "is", "in", "where", "requires", "ensures", "noexcept", "try", "throw", "catch", "constexpr", "consteval", "inline", "forceinline", "extern", "val", "var", "if", "else", "match", "while", "do", "for", "break",
                                    "continue", "return", "true", "false" }) {
                result.push_back(json::object{ { "label", keyword }, { "kind", 14 } });
            }
            for (const auto& op : layout_operations) {
                result.push_back(json::object{ { "label", op.name }, { "kind", 14 }, { "detail", op.signature }, { "documentation", op.description } });
            }
        }

        // Follow just the scopes enclosing the cursor. A declaration becomes
        // visible after its initializer, and an unbraced body has its own scope.
        std::map<std::string, symbol_id, std::less<>> visible;
        bool instruction_scope = false;
        const bool global_operand = slot && slot->storage == instruction_storage::global;
        auto add_variable = [&](node_id node) {
            const auto& syntax = tree[node];
            if (!std::holds_alternative<variable_declaration>(syntax.value) || end_of(syntax.span) >= byte) return;
            if (const auto id = unit.symbol_for(node)) {
                visible.insert_or_assign(context[*id].name, *id);
            }
        };
        // A match can be nested inside any operand, including a call argument.
        // Field locals are visible only in their own guard and body.
        if (!slot) {
            for (const auto& node : tree.nodes) {
                if (byte < node.span.offset || byte > end_of(node.span)) continue;
                const auto* selection = std::get_if<match_statement>(&node.value);
                if (!selection) continue;
                for (const auto& arm : selection->arms) {
                    if (arm.bindings.empty() || byte > end_of(tree[arm.body].span)) continue;
                    if (byte < tree[arm.guard.value_or(arm.body)].span.offset) continue;
                    for (auto binding : arm.bindings) add_variable(binding);
                }
            }
        }
        auto visit = [&](auto&& self, node_id node) -> void {
            const auto& syntax = tree[node];
            if (syntax.span.offset > byte) return;
            const auto end = end_of(syntax.span);
            if (end && byte >= end && text[end - 1] == '}') return;
            if (end < byte) {
                // During typing a missing '}' leaves whitespace beyond the
                // last consumed token outside the parser's recovered span.
                if (!end || prefix.find_first_not_of(" \r\n\t", end) != std::string_view::npos) return;
                if (const auto* loop = std::get_if<for_statement>(&syntax.value)) {
                    if (!std::holds_alternative<block_statement>(tree[loop->body].value)) return;
                }
            }
            const auto& value = syntax.value;
            if (const auto* fun = std::get_if<function_declaration>(&value)) {
                const auto* body = fun->body();
                if (!body || byte < tree[*body].span.offset) return;
                instruction_scope = fun->machine_target.empty() && fun->evaluation == evaluation_policy::ordinary;
                if (global_operand) return;
                for (const auto& owner : lineage(fun->machine_target)) {
                    auto add_storage = [&](const auto& storage) {
                        const auto id = context.files[owner.file_index].symbol_for(storage.declaration);
                        if (id) visible.try_emplace(storage.id.text, *id);
                    };
                    for (const auto& reg : owner.syntax->registers) add_storage(reg);
                    for (const auto& array : owner.syntax->groups) add_storage(array);
                }
                if (const auto id = unit.symbol_for(node)) {
                    for (const auto param : std::get<function_symbol>(context[*id].value).parameters) {
                        if (!context[param].name.empty()) visible.insert_or_assign(context[param].name, param);
                    }
                }
                self(self, *body);
            } else if (const auto* block = std::get_if<block_statement>(&value)) {
                if (block->architecture_scope) return;
                for (const auto child : block->statements) {
                    add_variable(child);
                    self(self, child);
                }
            } else if (const auto* attempt = std::get_if<try_expression>(&value)) {
                self(self, attempt->body);
                for (const auto& handler : attempt->handlers) {
                    const auto span = tree[handler.body].span;
                    if (byte < span.offset || byte >= end_of(span)) continue;
                    if (handler.binding) add_variable(*handler.binding);
                    self(self, handler.body);
                }
            } else if (const auto* loop = std::get_if<for_statement>(&value)) {
                add_variable(loop->initializer);
                self(self, loop->body);
            } else if (const auto* loop = std::get_if<pack_iteration>(&value)) {
                self(self, loop->body);
            } else if (const auto* loop = std::get_if<while_statement>(&value)) {
                self(self, loop->body);
            } else if (const auto* loop = std::get_if<do_while_statement>(&value)) {
                self(self, loop->body);
            } else if (const auto* selection = std::get_if<match_statement>(&value)) {
                for (const auto& arm : selection->arms) self(self, arm.body);
                if (selection->fallback) self(self, *selection->fallback);
            } else if (const auto* branch = std::get_if<if_statement>(&value)) {
                self(self, branch->then_branch);
                if (branch->else_branch) self(self, *branch->else_branch);
            }
        };
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            if (node.index > tree.root.index) break;
            if (!slot || global_operand) add_variable(node);
            visit(visit, node);
        }
        if (!global_operand) suggest_closure_parameters(index, byte, visible);

        // With a trailing dot, the parser can treat a call on the next line
        // as a qualified call. Recover only the path on the edited line.
        if (machine_body && line.ends_with('.')) {
            const auto receiver = std::visit([&](const auto& columns) {
                const auto& kinds = columns.kinds;
                if (kinds.size() < 2 || kinds.back() != token_kind::dot) return type_symbol::error;
                auto first = kinds.size() - 2;
                while (first >= 2 && kinds[first - 1] == token_kind::dot && kinds[first - 2] == token_kind::identifier) first -= 2;
                const auto token = [&](std::size_t i) { return line.substr(columns.starts[i], columns.lengths[i]); };
                const auto found = visible.find(token(first));
                if (found == visible.end()) return type_symbol::error;
                const auto& symbol = context[found->second].value;
                auto type = type_symbol::error;
                if (const auto* var = std::get_if<variable_symbol>(&symbol)) type = var->type.value_or(type_symbol::error);
                if (const auto* arg = std::get_if<parameter_symbol>(&symbol)) type = arg->type;
                for (auto i = first + 2; i < kinds.size(); i += 2) {
                    if (!is_machine_record(type)) return type_symbol::error;
                    const auto& record = context.record(type);
                    const auto& fields = record.syntax.fields;
                    const auto field = std::ranges::find_if(fields, [&](const auto& item) { return item.id.text == token(i); });
                    if (field == fields.end()) return type_symbol::error;
                    type = record.field_types[field - fields.begin()];
                }
                return type;
            }, tokens);
            if (is_machine_record(receiver) || !builtin_members(receiver).empty()) return member_completions(index, receiver);
        }

        if (word.starts_with("__")) return instruction_completions(index, byte, word, instruction_scope);
        if (slot && instruction_scope) {
            json::array operands;
            for (const auto& [name, id] : visible) {
                if (!name.starts_with(word)) continue;
                const auto& item = context[id];
                if (const auto* param = std::get_if<parameter_symbol>(&item.value)) {
                    if (slot->storage != instruction_storage::argument && slot->storage != instruction_storage::jvm_slot) continue;
                    if (param->requires_constant || (slot->written && (param->view_type || param->borrow == borrow_kind::view))) continue;
                } else if (const auto* var = std::get_if<variable_symbol>(&item.value)) {
                    if (slot->storage == instruction_storage::argument || (slot->written && var->read_only)) continue;
                } else continue;
                operands.push_back(json::object{ { "label", name }, { "kind", 6 }, { "detail", signature(id) } });
            }
            return operands;
        }
        if (machine_body && !visible.contains("target")) {
            result.push_back(json::object{ { "label", "target" }, { "kind", 6 }, { "detail", supports_signature } });
        }
        for (const auto& [path, id] : context.constants) {
            if (id.file_index != index && !visible.contains(short_name(path))) suggest(context.constants, path, 21, signature(id));
        }
        for (const auto& [path, id] : context.functions) {
            const auto& fn = context.function_syntax(id);
            if (fn.is_lambda || fn.owner.length || fn.template_origin || std::get<function_symbol>(context[id].value).default_inputs || (value_type && fn.evaluation == evaluation_policy::ordinary)) continue;
            if (fn.contracts.file_private) {
                if (id.file_index == index) visible.try_emplace(std::string(short_name(path.substr(0, path.find('$')))), id);
                continue;
            }
            if (!visible.contains(short_name(path))) suggest(context.functions, path, 3, signature(id));
        }
        if (!machine_body && position == instruction_position::outside) {
            for (const auto& [path, forms] : context.instructions) {
                const auto name = short_name(path);
                if (visible.contains(name) || context.functions.contains(path)) continue;
                bool ambiguous = false;
                if (unit.scope.lookup_function(context.functions, name, ambiguous) != context.functions.end() || ambiguous) continue;
                const auto item = suggestion(context.instructions, path, 3, {});
                if (!item) continue;
                for (const auto form : forms) suggest_instruction_calls(result, form, *item);
            }
        }
        for (const auto& [name, id] : visible) {
            const auto& item = context[id];
            const auto* var = std::get_if<variable_symbol>(&item.value);
            if (value_type && var && !var->read_only) continue;
            if (const auto* param = std::get_if<parameter_symbol>(&item.value)) {
                if (value_type && !param->requires_constant) continue;
                const auto& fn = context.function_syntax(param->function);
                if (!fn.parameters.empty() && fn.parameters.back().pack && fn.parameters.back().name.offset == item.name_span.offset) {
                    result.push_back(json::object{ { "label", name + "..." }, { "kind", 6 }, { "detail", "Expand parameter pack" } });
                }
            }
            const int kind = category(item) == function ? 3 : (var && var->read_only ? 21 : 6);
            json::object entry{ { "label", name }, { "kind", kind }, { "detail", signature(id) } };
            describe_callback(entry, binding_type(id));
            result.push_back(std::move(entry));
        }
        if (word == "_") return instruction_completions(index, byte, word, false, std::move(result));
        if (instruction_scope && statement == word && suggest_assembly(result, index, word, insertion))
            return json::object{ { "isIncomplete", true }, { "items", std::move(result) } };
        return result;
    }

    json::value analysis::request(std::string_view method, const json::value& params) const {
        const std::string_view uri = params.at("textDocument").at("uri").as_string();
        const auto found = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (found == files.end() || found->uri != uri) return nullptr;
        const std::size_t index = found - files.begin();
        if (method == "textDocument/inlayHint") return inlay_hints(index, params.at("range"));
        if (method == "textDocument/codeLens") return code_lenses(index);
        if (method == "textDocument/codeAction") return code_actions(index, params);
        if (method == "textDocument/documentSymbol") return symbols(index);
        if (method == "textDocument/semanticTokens/full") return semantic_tokens(index);

        const auto byte = byte_offset(index, params.at("position"));
        if (method == "jvav/analyzeFunction") return proof_request(index, byte, nullptr);
        if (method == "jvav/compareFunction") return proof_request(index, byte, &params.at("previousText"));
        if (method == "jvav/templateExpansion") return template_request(index, byte, params);
        if (method == "textDocument/signatureHelp") return signature_help(index, byte);
        if (method == "textDocument/completion") {
            const auto* options = params.as_object().if_contains("context");
            const auto* trigger = options && options->is_object() ? options->as_object().if_contains("triggerCharacter") : nullptr;
            return completions(index, byte, trigger && trigger->is_string() ? std::string_view(trigger->as_string()) : std::string_view{});
        }
        const auto* name = found->name_at(byte);
        if (!name) return nullptr;
        if (method == "textDocument/prepareRename") return rename(index, *name, nullptr);
        if (method == "textDocument/rename") return rename(index, *name, &params.at("newName"));
        if (method == "textDocument/hover") return hover(index, *name);

        const auto& target = name->target;
        if (std::holds_alternative<layout_site>(target) || std::holds_alternative<closure_site>(target)) return nullptr;
        if (std::holds_alternative<const assembly_opcode*>(target) || std::holds_alternative<const assembly_register*>(target)) return nullptr;
        if (std::holds_alternative<instruction_use>(target) || std::holds_alternative<member_access>(target) || std::holds_alternative<target_access>(target) || std::holds_alternative<contract_parameter>(target) || std::holds_alternative<const instruction_command*>(target)) return nullptr;
        if (const auto* type = std::get_if<type_symbol>(&target); type && !is_enum_type(*type) && !is_native_type(*type) && !is_machine_record(*type)) return nullptr;
        if (const auto* field = std::get_if<record_member>(&target); field && !field->index) return nullptr;
        if (method == "textDocument/definition") {
            if (!name->selections.empty()) {
                json::array locations;
                for (const auto& selection : name->selections) {
                    auto where = selected_location(selection);
                    if (!std::ranges::contains(locations, json::value(where))) locations.push_back(std::move(where));
                }
                return locations;
            }
            if (const auto candidates = name->machine_targets(); !candidates.empty()) {
                json::array locations;
                for (const auto& candidate : candidates) {
                    const auto definition = resolve(candidate, name->declaration);
                    if (!definition) continue;
                    auto hit = location(definition->file_index, definition->id);
                    if (candidates.size() == 1) return hit;
                    locations.push_back(std::move(hit));
                }
                if (locations.empty()) return nullptr;
                return locations;
            }
            if (const auto* local = std::get_if<binding_name>(&target))
                return location(local->file_index, files[local->file_index].locals.at(local->offset).name);
            if (const auto* source = std::get_if<template_source>(&target))
                return location(source->file_index, std::get<native_type_declaration>(definition(*source).value).name);
            if (std::holds_alternative<field_name>(target)) return selected_location(target);
            if (const auto* scalar = std::get_if<scalar_name>(&target)) {
                const auto& entry = context.declarations.scalars.at(scalar->index);
                const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
                return location(entry.file_index, std::get<scalar_declaration>(node.value).name);
            }
            if (const auto* id = std::get_if<symbol_id>(&target)) return location(id->file_index, context[*id].name_span);
            if (const auto* field = std::get_if<record_member>(&target)) {
                const auto& record = context.record(field->type);
                return location(record.file_index, record.syntax.fields.at(*field->index).id.span);
            }
            if (const auto* type = std::get_if<type_symbol>(&target); type && is_machine_record(*type)) {
                const auto& record = context.record(*type);
                return location(record.file_index, record.syntax.id.span);
            }
            if (const auto* type = std::get_if<type_symbol>(&target); type && is_native_type(*type)) return selected_location(target);
            const auto* member = std::get_if<enum_member>(&target);
            const auto& entry = context.declarations.definition(member ? member->type : std::get<type_symbol>(target));
            const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
            const auto& decl = std::get<enum_declaration>(node.value);
            return location(entry.file_index, member ? decl.members.at(member->ordinal) : decl.name);
        }

        const bool declarations = params.at("context").at("includeDeclaration").as_bool();
        json::array result;
        for (std::size_t i = 0; i < files.size(); ++i) {
            for (const auto& hit : files[i].names) {
                if ((declarations || !hit.declaration) && references(hit, *name)) {
                    result.push_back(location(i, hit.span));
                }
            }
        }
        return result;
    }
} // namespace jvav
