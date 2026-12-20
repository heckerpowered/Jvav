#include <analysis.h>
#include <messages.h>
#include <code_analysis/binding/exceptions.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <future>
#include <iterator>
#include <thread>
#include <tuple>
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

        // Leave ranking to the editor. Keep abbreviations such as "satadd"
        // for "saturating_add", but discard impossible matches before we
        // render signatures or build import edits.
        bool matches_completion(std::string_view name, std::string_view word) {
            auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; };
            for (const auto c : name) {
                if (word.empty()) return true;
                if (lower(c) == lower(word.front())) word.remove_prefix(1);
            }
            return word.empty();
        }

        bool is_identifier(std::string_view spelling) {
            return std::visit([](const auto& tokens) {
                return tokens.kinds.size() == 1 && tokens.kinds.front() == token_kind::identifier;
            }, lex({ 0, spelling }));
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
            { "completionProvider", json::object{ { "triggerCharacters", json::array{ ":", ".", "_", " ", "(", ",", "<", "\"", "/" } } } },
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

    analysis::analysis(const mamba::language_pack& language)
        : instructions{ std::string_view(language(msg::diagnostic_language)) == "zh" },
          compilation(language, true), context(compilation.result()) {}

    std::span<const analysis::builtin_member> analysis::integer_type_members() {
        static constexpr builtin_member limits[] = {
            { "min_value", {}, "Gets the smallest value this integer type can represent." },
            { "max_value", {}, "Gets the largest value this integer type can represent." }
        };
        return limits;
    }

    std::span<const analysis::builtin_member> analysis::builtin_members(type_symbol receiver) {
        if (is_text(receiver)) {
            static constexpr auto members = [](std::string_view view) {
                return std::array{
                    builtin_member{ "size", "usize", "Returns the number of code units in constant time. A single character can occupy multiple code units.", "()" },
                    builtin_member{ "byte_size", "usize", "Returns the number of bytes occupied by the encoded text.", "()" },
                    builtin_member{ "empty", "bool", "Returns `true` if the text contains no code units.", "()" },
                    builtin_member{ "code_units", view, "Returns a view of all code units without copying the text.", "()" },
                    builtin_member{ "is_boundary", "bool", "Returns `true` if `index` starts a Unicode scalar or equals the length in code units.", "(index: usize)" },
                    builtin_member{ "slice", view, "Returns a view from `first` up to but excluding `end`. Both code unit offsets must be Unicode scalar boundaries.", "(first: usize, end: usize)" }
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
            { "length", "int", "Gets the number of array elements. Valid indices start at zero and are less than `length`." }
        };
        static constexpr builtin_member fixed[] = {
            { "length", "usize", "Gets the number of elements in this inline array at compile time." }
        };
        static constexpr builtin_member reg[] = {
            { "encoding", "uint32", "Gets the instruction encoding of this register. Its index in a register array can differ from its encoding." }
        };
        static constexpr builtin_member operand[] = {
            { "bit_width", "int", "Gets the bit width of this integer component. A wide integer can span multiple components." },
            { "is_signed", "bool", "Indicates whether the original integer type is signed. All components share this value." },
            { "is_constant", "bool", "Indicates whether the integer value is known during instruction selection." },
            { "constant", "uint64", "Gets the constant bits of this operand. Check `is_constant` before reading them." },
            { "operation", "operation", "Identifies the operation that produced the operand. Compare it with a member of `std.intrinsic.operation`." },
            { "left", "operand", "Gets the left input of the binary operation that produced this operand." },
            { "right", "operand", "Gets the right input of the binary operation that produced this operand." },
            { "use_register", "operand", "Requires a specific physical register for this operand, as in `right.use_register(x0)`.", "(location: register)", type_symbol::register_value },
            { "use_register", "operand", "Lets the allocator choose a register from the specified array, as in `right.use_register(low)`.", "(registers: register[])", array_of(type_symbol::register_value) }
        };
        if (is_fixed_array(receiver)) return fixed;
        if (is_array_type(receiver)) return array;
        if (receiver == type_symbol::register_value) return reg;
        if (receiver == type_symbol::machine_operand) return operand;
        return {};
    }

    // Use the same signatures as completion and hover. These read-only pages
    // stay outside the compilation so they cannot shadow real declarations.
    const std::map<type_symbol, analysis::builtin_document>& analysis::builtin_documents() {
        static const auto pages = [] {
            std::map<type_symbol, builtin_document> result;
            for (const auto& [name, type] : builtin_types) {
                if (!is_text(type) || result.contains(type)) continue;
                auto& page = result[type];
                page.uri = "jvav-stdlib:/builtins/" + std::string(name) + ".jvav";
                std::size_t line = 0;
                auto append_line = [&](std::string_view text) {
                    page.text.append(text).push_back('\n');
                    line += 1 + std::ranges::count(text, '\n');
                };
                append_line("// Built-in members of " + std::string(name));
                for (const auto& member : builtin_members(type)) {
                    append_line("");
                    append_line("/** " + std::string(member.description) + " */");
                    const auto prefix = (member.method() ? "fun " : "val ") + std::string(name) + ".";
                    page.ranges.emplace(&member, json::object{
                        { "start", json::object{ { "line", line }, { "character", prefix.size() } } },
                        { "end", json::object{ { "line", line }, { "character", prefix.size() + member.name.size() } } }
                    });
                    append_line(prefix + member.signature());
                }
            }
            return result;
        }();
        return pages;
    }

    std::optional<std::string_view> analysis::builtin_source(std::string_view uri) {
        for (const auto& [type, page] : builtin_documents()) {
            if (page.uri == uri) return page.text;
        }
        return std::nullopt;
    }

    void analysis::update(const documents& inputs) {
        std::vector<source_revision> revisions;
        mamba::c_header_calls c_calls;
        std::vector<file> next;
        next.reserve(inputs.size());
        revisions.reserve(inputs.size());
        bool changed = inputs.size() != files.size();

        // Both lists are in URI order. Editor and disk snapshots can share
        // identical bytes even when opening or closing replaces the buffer.
        std::size_t old = 0;
        for (const auto& [uri, input] : inputs) {
            const auto& text = input.text();
            if (uri == header_uri && text == headers.text) {
                c_calls = headers.calls;
                c_calls.file_index = revisions.size();
            }
            while (old < files.size() && files[old].uri < uri) ++old;
            if (old < files.size() && files[old].uri == uri) {
                const auto index = old++;
                auto& prior = files[index];
                if (prior.text == text || *prior.text == *text) {
                    // Unchanged syntax and bindings still reference the original buffer.
                    revisions.push_back({ *prior.text, index });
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
        if (!changed && context.c_calls == c_calls) return;
        const auto rebound = compilation.update(revisions, c_calls);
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
        // Name lookup can follow captures into another file. Publish those
        // mappings first. Each remaining job writes only its own file's
        // occurrences or the independent completion cache.
        std::vector<default_arguments> defaults;
        defaults.reserve(rebound.size());
        for (const auto i : rebound) defaults.push_back(index_declarations(i));
        std::atomic_size_t next_job{0};
        auto index = [&] {
            for (;;) {
                const auto job = next_job.fetch_add(1, std::memory_order_relaxed);
                if (job == 0) cache_completions(rebound);
                else if (job <= rebound.size()) index_names(rebound[job - 1], defaults[job - 1]);
                else return;
            }
        };
        // Leave cores for typing, Clang and other projects. A small local
        // edit does not need one thread per file in the standard library.
        const auto limit = std::min(4u, std::thread::hardware_concurrency());
        const auto jobs = rebound.size() >= 8 ? limit : context.functions.size() >= 64 ? std::min(2u, limit) : 1u;
        std::vector<std::future<void>> workers;
        for (unsigned n = 1; n < jobs; ++n) workers.push_back(std::async(std::launch::async | std::launch::deferred, index));
        index();
        for (auto& worker : workers) worker.get();
    }

    void analysis::cache_completions(std::span<const std::size_t> rebound) {
        for (const auto i : rebound) files[i].completions.clear();
        for (const auto& [path, id] : context.constants) {
            auto& cache = files[id.file_index].completions;
            if (cache.contains(id.index)) continue;
            const auto& var = std::get<variable_symbol>(context[id].value);
            json::object item{{"label", short_name(path)}, {"kind", 21}, {"detail", signature(id)}};
            attach_completion_documentation(item, id.file_index, definition({id.file_index, var.declaration.index}).span);
            cache.emplace(id.index, cached_completion{std::move(item), {}});
        }
        for (const auto& [key, id] : context.functions) {
            const auto& fn = context.function_syntax(id);
            const auto& fun = std::get<function_symbol>(context[id].value);
            if (fn.is_lambda || fn.owner.length || fn.template_origin || fun.default_inputs || fn.contracts.file_private) continue;
            auto& entry = files[id.file_index].completions[id.index];
            const function_effects effects{fun.inferred_pure, fun.inferred_noalloc, fun.inferred_isolated, fun.inferred_noreturn,
                                           fun.is_noexcept(), fun.mutable_receiver, fun.inferred};
            if (entry.effects == effects) continue;
            entry.effects = effects;
            entry.item = {{"label", short_name(context[id].name)}, {"kind", 3}, {"detail", signature(id)}};
            attach_function_documentation(entry.item, id);
        }
    }

    analysis::default_arguments analysis::index_declarations(std::size_t i) {
        auto& names = files[i].names;
        auto& numbers = files[i].numbers;
        names.clear();
        files[i].locals.clear();
        numbers.clear();
        const auto& unit = context.files[i];
        auto& unresolved = files[i].unresolved_overloads;
        unresolved.clear();
        for (const auto& diagnostic : unit.binding_diagnostics) {
            if (diagnostic.candidates.empty()) continue;
            const auto candidate = diagnostic.candidates.front();
            const auto id = context.files[candidate.file_index].symbol_for({ candidate.node_index });
            if (id && !context.function_overloads(*id).empty()) unresolved.emplace(end_of(diagnostic.span), candidate);
        }
        // Default expressions are bound in generated bodies. Use the bound
        // copy for lookup, and point captures back to the source parameter.
        default_arguments default_nodes;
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
                if (var->declaration.index > unit.syntax.tree.root.index || unit.symbols[j].is_implicit_local()) continue;
            }
            const auto span = unit.symbols[j].name_span;
            if (span.length) names.push_back({ span, symbol_id{ i, j }, true });
        }
        return default_nodes;
    }

    void analysis::index_names(std::size_t i, const default_arguments& default_nodes) {
        auto& names = files[i].names;
        auto& numbers = files[i].numbers;
        const auto& unresolved = files[i].unresolved_overloads;
        const auto& unit = context.files[i];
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
            auto access = target_access::incomplete;
            if (method.text(text) == "supports") access = target_access::supports;
            if (method.text(text) == "choose") access = target_access::choose;
            names.push_back({ method, access, false });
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
            auto id = unit.binding_for({ index });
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
                if (syntax.span.length && (type == type_symbol::integer || type == type_symbol::real)) numbers.push_back(syntax.span);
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
                        else if (decl->forward_declaration() && is_struct_type(found->second) && !entry.is_union && entry.name == found->first)
                            names.push_back({ decl->name, found->second, false });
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
                if (call && (call->instruction == instruction_kind::supports || call->instruction == instruction_kind::choose)) {
                    index_target({ call->name.offset, std::string_view("target").size() }, last_identifier(call->name, text));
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
                if (target && context[*target].is_implicit_local()) continue;
                if (call && !target) {
                    if (unresolved.contains(end_of(span))) continue;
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
                            const auto id = context.lookup_extension(unit.scope, receiver->type, receiver->scalar, call->name.text(text), ambiguous);
                            if (id && context.function_overloads(*id).empty())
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
        // Index only source expressions. Instantiated copies share their source positions.
        auto& sites = files[i].hint_sites;
        sites.clear();
        for (std::size_t j = 0; j < unit.syntax.tree.root.index; ++j) {
            const auto& node = nodes[j];
            if (node.query) sites.push_back({ node.span, { j }, hint_kind::constraint });
            if (const auto* call = std::get_if<call_expression>(&node.value)) {
                const auto anchor = last_identifier(call->name, text);
                const auto id = unit.symbol_for({ j });
                if (id) {
                    const auto& arguments = context.files[id->file_index].function_arguments;
                    const auto found = arguments.find(id->index);
                    if (found != arguments.end() && call->template_arguments.size() < found->second.size())
                        sites.push_back({ anchor, { j }, hint_kind::arguments });
                }
                const auto* value = unit.expression_for({ j });
                if (value && !std::holds_alternative<std::monostate>(value->constant) &&
                    (id || unit.evaluated.values.contains(j)))
                    sites.push_back({ anchor, { j }, hint_kind::result });
            } else if (const auto* var = std::get_if<variable_declaration>(&node.value); var && var->requires_constant) {
                const auto& expr = nodes[var->initializer.index];
                if (!std::holds_alternative<call_expression>(expr.value) && !std::holds_alternative<literal_expression>(expr.value))
                    sites.push_back({ var->name, var->initializer, hint_kind::result });
            }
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
        if (const auto* origin = header_at(index, span)) {
            const auto position = [&](std::size_t delta) {
                return json::object{{"line", origin->line}, {"character", origin->character + delta}};
            };
            return {{"uri", origin->uri}, {"range", json::object{{"start", position(0)}, {"end", position(origin->length)}}}};
        }
        return { { "uri", files[index].uri }, { "range", range(index, span) } };
    }

    json::array analysis::diagnostics(std::size_t index) const {
        json::array result;
        const std::string_view text = *files[index].text;
        if (!headers.error.empty() || !cpp_headers.error.empty()) {
            const auto tokens = lex_directives(text);
            for (std::size_t i = 2; i < tokens.kinds.size(); ++i) {
                if (tokens.kinds[i - 2] != token_kind::import_keyword || tokens.kinds[i] != token_kind::string_literal) continue;
                const auto kind = text.substr(tokens.starts[i - 1], tokens.lengths[i - 1]);
                if (kind != "C" && kind != "cpp") continue;
                const auto& cache = kind == "cpp" ? cpp_headers : headers;
                if (cache.error.empty()) continue;
                result.push_back(json::object{{"range", range(index, {tokens.starts[i], tokens.lengths[i]})},
                    {"message", cache.error}, {"source", "Jvav"}, {"severity", 1}});
            }
        }
        for (const auto& issue : cpp_errors) {
            if (issue.file != index) continue;
            result.push_back(json::object{{"range", range(index, {issue.offset, issue.length})},
                {"message", issue.message}, {"source", "Jvav"}, {"severity", 1}});
        }
        auto publish = [&](std::size_t owner, diagnostic_view view, const binding_diagnostic* binding) {
            auto [span, message, severity] = view;
            if (owner == index && std::ranges::any_of(cpp_errors, [&](const auto& issue) {
                return issue.file == index && issue.offset == span.offset;
            })) return;
            json::array related;
            std::string explanation;
            if (binding) {
                for (const auto& note : binding->notes)
                    related.push_back(json::object{ { "location", location(owner, note.span) }, { "message", note.message } });
            }
            if (binding && binding->has_context()) {
                auto detail = explain_template(context, owner, *binding,
                    [&](std::size_t file) -> std::string_view { return *files[file].text; });
                if (detail.primary && detail.primary->file_index == index) {
                    span = detail.primary->span;
                } else if (binding->custom_assertion && detail.primary) {
                    return;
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
            if (annotation && is_pointer(type) && read_only_pointer(path_name(annotation->text(*files[id.file_index].text))))
                return context.declarations.spelling(type) + " view";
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
            const bool analyzed = format != signature_format::declaration && !declaration.external() && declaration.body() && context.files[id.file_index].flow_for(fun->declaration);
            if (declaration.contracts.file_private) result = "private ";
            if (const auto* external = declaration.external()) {
                result += "extern ";
                result += external->abi_name.text(*files[id.file_index].text);
                if (external->imported) {
                    result += external->dynamic() ? " dynamic import" : " import";
                    if (external->optional()) result += '?';
                    result += " \"" + external->imported->library + "!";
                    result += context.external_name(id);
                    result += '"';
                }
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
            const bool cpp = files[id.file_index].uri == cpp_header_uri;
            const bool constructor = cpp && declaration.is_static;
            if (!constructor) {
                if (declaration.is_static) result += "static ";
                else if (declaration.has_receiver() && !declaration.extension && !cpp) result += fun->mutable_receiver ? "mut " : "view ";
                result += "fun ";
            }
            if (declaration.extension) {
                const auto& receiver = context[fun->parameters.front()];
                result += receiver.scalar ? context.declarations.scalars[*receiver.scalar].name :
                    context.declarations.spelling(std::get<parameter_symbol>(receiver.value).type);
                result += ".";
            }
            const auto name = (constructor ? declaration.owner : declaration.name).text(*files[id.file_index].text);
            const auto& instances = context.files[id.file_index].function_arguments;
            const auto instance = instances.find(id.index);
            if (!(cpp && declaration.has_receiver()) && instance != instances.end() && (!declaration.template_origin || !abbreviated_template({ id.file_index, declaration.template_origin->index })))
                result += instance_name(name, instance->second);
            else result += cpp ? cpp_import_spelling(name) : std::string(name);
            result += '(';
            const std::size_t first = declaration.has_receiver() ? 1 : 0;
            for (auto i = first; i < fun->parameters.size(); ++i) {
                if (i != first) result += ", ";
                result += signature(fun->parameters[i]);
            }
            if (fun->c_variadic) result += ", ...";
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
            if (const auto* ext = declaration.external(); ext && ext->fallback) {
                result += " else ";
                if (ext->forwarded_call) {
                    const auto& call = context.files[id.file_index].syntax.tree[*ext->forwarded_call];
                    result += std::get<call_expression>(call.value).name.text(*files[id.file_index].text);
                } else result += "{ ... }";
            }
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
            const auto mode = param->borrow == borrow_kind::mut ? "mut " : param->borrow == borrow_kind::view ? "view " : "";
            if (!declaration.patterns.empty() || !declaration.machine_target.empty()) {
                const auto& syntax = declaration.parameters[index];
                if (syntax.inferred_type) return (syntax.requires_constant ? "constexpr " : "") + item.name;
                auto type = std::string(syntax.type.text(*files[id.file_index].text));
                if (syntax.borrow == borrow_kind::view && pointer_spelling(path_name(type))) type = "(" + type + ")";
                return item.name + ": " + (syntax.view_pack ? "view " : mode) + type + (syntax.pack ? "..." : "") + default_value;
            }
            auto name = item.name;
            if (declaration.template_origin && name.contains('$')) {
                const auto& original = context.files[id.file_index].syntax.tree[*declaration.template_origin];
                const auto& params = std::get<function_declaration>(original.value).parameters;
                name = std::string(item.name_span.text(*files[id.file_index].text)) + "[" +
                       std::to_string(index + 1 - params.size()) + "]";
            }
            const auto annotation = std::cmp_less(index, declaration.parameters.size())
                ? std::optional{ declaration.parameters[index].type } : std::nullopt;
            auto type = display_type(param->type, annotation);
            if (param->borrow == borrow_kind::view && is_pointer(param->type)) type = "(" + type + ")";
            return (param->requires_constant ? "constexpr " : "") + name + ": " + mode + type + default_value;
        }
        const auto& var = std::get<variable_symbol>(item.value);
        const auto& tree = context.files[id.file_index].syntax.tree;
        const auto& declaration = std::get<variable_declaration>(tree[var.declaration].value);
        if (declaration.requires_constant && var.type == type_symbol::register_value) return std::string(tree[var.declaration].span.text(*files[id.file_index].text));
        if (declaration.requires_constant && var.type == array_of(type_symbol::register_value)) return "val " + item.name + ": register[]";
        const bool slot_view = declaration.type && read_only_pointer(path_name(declaration.type->text(*files[id.file_index].text)));
        const bool show_val = var.read_only && (!slot_view || declaration.keyword == token_kind::val_keyword);
        auto result = (declaration.requires_constant ? "constexpr val " : show_val ? "val " : "var ") + item.name;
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
                json::object item{ { "label", name }, { "kind", 2 }, { "detail", signature(id) } };
                attach_function_documentation(item, id);
                result.push_back(std::move(item));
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
            if (ambiguous || (target && context[*target].name != context[id].name)) continue;
            json::object item{ { "label", name }, { "kind", 2 } };
            if (!target) {
                const auto& space = context.files[id.file_index].scope.name;
                if (fn.contracts.file_private || space.empty() || space == scope.name || std::ranges::contains(scope.imports, space)) continue;
                auto candidate = scope;
                candidate.imports.push_back(space);
                const auto imported = context.lookup_extension(candidate, receiver, scalar, name, ambiguous);
                if (ambiguous || !imported || context[*imported].name != context[id].name) continue;
                insertion.attach(item, space);
            }
            item["detail"] = signature(id);
            attach_function_documentation(item, id);
            result.push_back(std::move(item));
        }
        return result;
    }

    void analysis::suggest_methods(json::array& result, std::string_view owner, bool is_static) const {
        const auto prefix = method_key(owner, {});
        for (const auto& [key, id] : context.functions) {
            if (!key.starts_with(prefix) || std::get<function_symbol>(context[id].value).default_inputs) continue;
            const auto& method = context.function_syntax(id);
            if (files[id.file_index].uri == cpp_header_uri &&
                (method.is_static || method.name.text(*files[id.file_index].text).starts_with("_cpp_"))) continue;
            if (!method.owner.length || method.template_origin || method.is_static != is_static) continue;
            json::object item{ { "label", method.name.text(*files[id.file_index].text) }, { "kind", 2 }, { "detail", signature(id) } };
            attach_function_documentation(item, id);
            result.push_back(std::move(item));
        }
    }

    void analysis::suggest_cpp(json::array& result, std::string_view owner, std::string_view prefix, bool members) const {
        if (!cpp_environment) return;
        std::set<std::string> existing;
        for (const auto& entry : result) {
            const auto& label = entry.as_object().at("label").as_string();
            existing.emplace(label.data(), label.size());
        }
        const auto candidates = mamba::cpp_candidates(*cpp_environment, owner, prefix, members);
        for (const auto& candidate : candidates) {
            if (existing.contains(candidate.name)) continue;
            const int kind = members ? 2 : candidate.record ? 7 : 3;
            result.push_back(json::object{{"label", candidate.name}, {"kind", kind}, {"detail", candidate.detail}});
        }
    }

    json::array analysis::declared_members(type_symbol receiver) const {
        json::array result;
        auto method = [&](std::string_view name, std::string detail, std::string_view summary) {
            result.push_back(json::object{
                { "label", name }, { "kind", 2 }, { "detail", std::move(detail) },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.localized(summary) } } }
            });
        };
        const auto element = context.declarations.vector_element(receiver);
        if (element != type_symbol::error) {
            const auto type = context.declarations.spelling(element);
            method("size", "size(): usize", "Returns the number of elements currently in the vector.");
            method("capacity", "capacity(): usize", "Returns the number of elements the vector can hold without reallocating.");
            method("reserve", "reserve(count: usize)", "Reserves space for at least `count` elements without changing the size.");
            method("push_back", "push_back(value: " + type + ")", "Appends one element and invalidates existing iterators.");
            method("pop_back", "pop_back(): " + type, "Removes and returns the last element. An empty vector traps.");
            method("clear", "clear()", "Removes all elements and keeps the allocated capacity for reuse.");
        }
        if (is_struct_pointer(receiver)) receiver = pointee(receiver);
        if (is_struct_type(receiver) || is_class_type(receiver)) {
            const auto& record = context.declarations.native_definition(receiver);
            const auto* decl = record.closure_environment ? nullptr :
                std::get_if<native_type_declaration>(&definition({ record.file_index, record.node_index }).value);
            for (std::size_t i = 0; !record.cpp_object() && i < record.fields.size(); ++i) {
                const auto& [name, type] = record.fields[i];
                json::object item{ { "label", name }, { "kind", 5 }, { "detail", context.declarations.spelling(type) } };
                if (decl && decl->fields && i < decl->fields->size())
                    attach_completion_documentation(item, record.file_index, decl->fields->at(i).name);
                describe_callback(item, type);
                result.push_back(std::move(item));
            }
            suggest_methods(result, record.name, false);
            if (record.cpp_object()) suggest_cpp(result, record.name, {}, true);
            if (record.span_pointer != type_symbol::error)
                method("subspan", "subspan(offset: usize, count: usize): " + record.name,
                       "Borrows `count` elements starting at `offset` without copying. An out-of-bounds range traps.");
            return result;
        }
        if (is_machine_record(receiver)) {
            const auto& record = context.record(receiver);
            for (const auto& member : record.syntax.fields) {
                const auto detail = member.span.text(*files[record.file_index].text);
                json::object item{ { "label", member.id.text }, { "kind", 5 }, { "detail", detail } };
                attach_completion_documentation(item, record.file_index, member.span);
                result.push_back(std::move(item));
            }
            return result;
        }
        for (const auto& member : builtin_members(receiver)) {
            json::object item{
                { "label", member.name }, { "kind", member.method() ? 2 : 10 }, { "detail", member.signature() },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.localized(member.description) } } }
            };
            if (member.method()) item["labelDetails"] = json::object{ { "detail", member.parameters } };
            result.push_back(std::move(item));
        }
        return result;
    }

    bool analysis::import_insertion::append_matches(json::array& items, std::span<const import_candidate> candidates, std::string_view word) const {
        // Limit the response, never the index. Exact matches are also used
        // by quick fixes and must retain every possible namespace.
        constexpr std::size_t limit = 128;
        struct match {
            const import_candidate* candidate;
            std::string_view label;
            bool prefix;
        };
        std::vector<match> matches;
        auto append = [&](const import_candidate& candidate) {
            auto item = candidate.item;
            attach(item, candidate.space);
            items.push_back(std::move(item));
        };
        for (const auto& candidate : candidates) {
            const std::string_view label = candidate.item.at("label").as_string();
            if (label == word) append(candidate);
            else if (matches_completion(label, word)) matches.push_back({ &candidate, label, label.starts_with(word) });
        }
        const bool incomplete = matches.size() > limit;
        if (incomplete) {
            std::ranges::partial_sort(matches, matches.begin() + limit, {}, [](const match& entry) {
                return std::tuple{ !entry.prefix, entry.label.size(), entry.label, std::string_view(entry.candidate->space) };
            });
            matches.resize(limit);
        }
        for (const auto& match : matches) append(*match.candidate);
        return incomplete;
    }

    std::optional<analysis::name_completion> analysis::edited_name(std::string_view uri, std::string_view text) const {
        const auto file = std::ranges::lower_bound(files, uri, {}, &file::uri);
        if (file == files.end() || file->uri != uri) return {};

        // Compare with the last analysis, not the previous keystroke. Several
        // edits can share a scope only if the entire surrounding text agrees.
        const std::string_view previous = *file->text;
        const auto common = std::ranges::mismatch(previous, text).in1 - previous.begin();
        const auto start = previous.substr(0, common).find_last_not_of(identifier_characters) + 1;
        const auto old_end = std::min(previous.size(), previous.find_first_not_of(identifier_characters, start));
        const auto end = std::min(text.size(), text.find_first_not_of(identifier_characters, start));
        if (start == end || previous.substr(old_end) != text.substr(end)) return {};
        const auto word = text.substr(start, end - start);
        const auto old_word = previous.substr(start, old_end - start);
        if (!is_identifier(word) || (!old_word.empty() && !is_identifier(old_word))) return {};

        // Parse just the edited file once per site. Inserting an expression
        // into a blank line can extend a previously incomplete initializer.
        const std::size_t index = file - files.begin();
        const auto& syntax = context.files[index].syntax;
        const auto parsed = parse_sources({ &text, 1 }, {}, syntax.language);
        const auto& tree = parsed.front().tree;
        const auto before = text.substr(0, start);
        const auto separator = before.find_last_not_of(" \t\r\n");
        const bool member = separator != before.npos && before[separator] == '.';
        auto matches = [&](source_span span) { return span.offset == start && end_of(span) == end; };
        const bool expression = std::ranges::any_of(tree.nodes, [&](const auto& node) {
            if (const auto* call = std::get_if<call_expression>(&node.value)) return matches(call->name);
            if (const auto* path = std::get_if<qualified_name_expression>(&node.value)) return matches(path->member);
            if (const auto* op = std::get_if<unary_expression>(&node.value)) return op->operation == token_kind::dot && matches(op->operator_span);
            return std::holds_alternative<name_expression>(node.value) && matches(node.span);
        });
        if (!expression) return {};
        const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
        const bool inside_body = std::ranges::any_of(members, [&](node_id id) {
            const auto& node = tree[id];
            if (const auto* fn = std::get_if<function_declaration>(&node.value)) {
                if (!fn->body() || !fn->machine_target.empty()) return false;
                const auto span = tree[*fn->body()].span;
                return span.offset <= start && end <= end_of(span);
            }
            return std::holds_alternative<variable_declaration>(node.value) && node.span.offset < start && end <= end_of(node.span);
        });
        if (!inside_body) return {};
        const auto& starts = syntax.lexical.line_starts;
        const std::size_t line = std::ranges::upper_bound(starts, start) - starts.begin() - 1;
        name_completion edit;
        edit.start = start;
        edit.end = old_end;
        edit.line = line;
        edit.column = file->utf16_offset(start) - file->utf16_offset(starts[line]);
        edit.word = word;
        completion_capture capture{ edit, {} };
        for (const auto& node : tree.nodes) {
            const auto* var = std::get_if<variable_declaration>(&node.value);
            if (var && node.span.offset < start && end <= end_of(node.span)) capture.initializers.push_back(var->name.offset);
        }
        auto members_at_dot = completions(index, old_end, {}, &capture);
        if (member) {
            // Member lookup only depends on the receiver. Keep the complete
            // list as in a dot-triggered request, including extension imports.
            if (!members_at_dot.is_array() || members_at_dot.as_array().empty()) return {};
            // C and C++ namespace candidates are prefix-indexed. A change
            // of the first letter must look up a different group of names.
            const auto owner = before.substr(0, separator);
            const auto path = owner.substr(owner.find_last_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") + 1);
            edit.member = path != "C" && path != "cpp" && !path.starts_with("cpp.");
            edit.names = std::move(members_at_dot.as_array());
            edit.source = file->text;
        }
        if (!edit.source) return {};
        return edit;
    }

    bool analysis::name_completion::update(std::string_view text) {
        const std::string_view previous = *source;
        const auto suffix = previous.substr(end);
        if (text.size() <= start + suffix.size() || (!member && text[start] != word.front())) return false;
        if (!text.starts_with(previous.substr(0, start)) || !text.ends_with(suffix)) return false;
        const auto next = text.substr(start, text.size() - start - suffix.size());
        if (next.find_first_not_of(identifier_characters) != next.npos || !is_identifier(next)) return false;
        word = next;
        return true;
    }

    std::optional<json::value> analysis::name_completion::complete(const json::value& params) const {
        const auto& position = params.at("position");
        if (position.at("line").to_number<std::size_t>() != line ||
            position.at("character").to_number<std::size_t>() != column + word.size()) return {};
        const auto* options = params.as_object().if_contains("context");
        if (options && options->is_object()) {
            const auto* trigger = options->as_object().if_contains("triggerCharacter");
            if (trigger && (!word.ends_with('_') || trigger->as_string() != "_")) return {};
        }
        if (member) return names;
        if (word.starts_with("__")) {
            const json::object begin{ { "line", line }, { "character", column } };
            return instructions.references(word, scope ? &*scope : nullptr, insertion, { { "start", begin }, { "end", position } });
        }
        json::array result;
        for (const auto& item : names) {
            if (matches_completion(item.at("label").as_string(), word)) result.push_back(item);
        }
        const bool incomplete = insertion.append_matches(result, imports, word);
        if (word == "_") return instructions.references(word, nullptr, insertion, {}, std::move(result));
        const bool more_instructions = scope && instructions.suggest_assembly(result, *scope, word, insertion);
        if (incomplete || more_instructions)
            return json::object{ { "isIncomplete", true }, { "items", std::move(result) } };
        return result;
    }

    json::value analysis::completions(std::size_t index, std::size_t byte, std::string_view trigger, completion_capture* capture, std::optional<header_language>* search) const {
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
        const auto original = line.substr(line.find_last_not_of(identifier_characters) + 1);
        // Capture only the first letter's matches so backspacing works too.
        const auto word = capture ? std::string_view(capture->choices.word).substr(0, 1) : original;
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
        const auto before_word = prefix.substr(0, byte - original.size());
        const auto separator = before_word.find_last_not_of(" \t\r\n");
        const bool after_colon = separator != prefix.npos && prefix[separator] == ':' && !unit.syntax.machines.architectures.empty();
        const auto call = files[index].call_at(separator);
        const auto tokens = lex({ start, line });
        if (header_paths && importing) {
            const auto path = std::visit([&](const auto& columns) -> std::optional<json::array> {
                using enum token_kind;
                for (std::size_t i = 2; i < columns.kinds.size(); ++i) {
                    if (columns.kinds[i - 2] != import_keyword || columns.kinds[i - 1] != identifier) continue;
                    const auto kind = line.substr(columns.starts[i - 1], columns.lengths[i - 1]);
                    const bool angle = kind == "cpp" && columns.kinds[i] == less;
                    if (kind != "cpp" && kind != "C") continue;
                    if (!angle && columns.kinds[i] != unterminated_string) continue;
                    const auto literal = line.substr(columns.starts[i]);
                    if ((!angle && !literal.starts_with('"')) || literal.contains('\\') || literal.contains('\0')) continue;
                    if (angle && literal.find_first_of(">\t ;") != literal.npos) continue;
                    return header_completions(index, byte, literal.substr(1), kind == "cpp", angle, search);
                }
                return {};
            }, tokens);
            if (path) return *path;
        }
        if (trigger == "\"" || trigger == "/") return result;
        if (std::visit([](const auto& columns) {
            if (columns.kinds.empty()) return false;
            const auto last = columns.kinds.back();
            return last == token_kind::unterminated_string || last == token_kind::unterminated_character;
        }, tokens)) return result;

        const auto position = in_mode || importing ? instruction_position::outside : suggest_instruction_syntax(result, index, before_word);
        if (position == instruction_position::argument) return result;
        const bool layout_query = prefix.contains("offsetof") || prefix.contains("alignof") || prefix.contains("sizeof");
        const auto active = !importing && !in_mode && (prefix.contains('<') || layout_query || imports_native_instructions(unit.scope))
            ? arguments_at(index, byte) : std::nullopt;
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
        const bool in_register = active && active->register_position.has_value();
        std::optional<instruction_slot> slot;
        if (active && active->accepts_register() && register_operand_name.starts_with(word)) {
            result.push_back(json::object{
                { "label", register_of.label }, { "kind", 3 }, { "detail", register_of.name },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.description(register_of) } } }
            });
        }
        if (!in_register && !type_operand && !in_template && !importing && !in_mode && position == instruction_position::outside && statement.contains('('))
            slot = suggest_operands(result, index, byte, statement, word);
        if ((trigger == "," || trigger == "<") && !in_template && !type_operand) return result;
        const auto* arrow = separator != prefix.npos && prefix[separator] == '>' ? files[index].name_at(separator) : nullptr;
        const bool after_lambda = arrow && std::holds_alternative<closure_site>(arrow->target);
        if (trigger == " " && !slot && !in_register && !in_template && !type_operand && !importing && !model && !overriding && !address_space && !in_mode && call == call_context::ordinary && !after_colon && !after_lambda) return result;
        if (trigger == "(" && !slot && !in_register && !type_operand && !in_mode && header != "instruction(" && call == call_context::ordinary) return result;

        const auto& declarations = context.declarations;
        auto integer_limits = [&](type_symbol type) {
            json::array items;
            for (const auto& member : integer_type_members()) {
                items.push_back(json::object{
                    { "label", member.name }, { "kind", 21 }, { "detail", integer_member_signature(type, member.name) },
                    { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.localized(member.description) } } }
                });
            }
            return items;
        };
        if (const auto* name = files[index].name_at(byte)) {
            if (const auto* field = std::get_if<record_member>(&name->target); field && !name->declaration) return member_completions(index, field->type);
            if (const auto* part = std::get_if<target_access>(&name->target); part && *part != target_access::receiver) {
                result.push_back(json::object{
                    { "label", "supports" }, { "kind", 2 }, { "detail", supports_signature },
                    { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.localized(supports_description) } } }
                });
                result.push_back(json::object{
                    { "label", "choose" }, { "kind", 2 }, { "detail", choose_signature },
                    { "documentation", json::object{ { "kind", "markdown" }, { "value", instructions.localized(choose_description) } } }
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
            const auto after_c_header = std::visit([&](const auto& columns) {
                using enum token_kind;
                auto n = columns.kinds.size();
                if (n && !original.empty() && columns.kinds.back() == identifier) --n;
                return n >= 3 && columns.kinds[n - 3] == import_keyword && columns.kinds[n - 2] == identifier &&
                    line.substr(columns.starts[n - 2], columns.lengths[n - 2]) == "C" && columns.kinds[n - 1] == string_literal;
            }, tokens);
            if (after_c_header) {
                if (matches_completion("link", word)) result.push_back(json::object{ { "label", "link" }, { "kind", 14 } });
                return result;
            }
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
                        result.push_back(json::object{ { "label", id }, { "kind", 10 }, { "detail", instructions.localized(address_space_description(id)) } });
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
        std::vector<import_candidate> imports;
        auto suggest = [&](const auto& entries, std::string_view path, int kind, std::string_view detail, std::optional<template_source> source = {}) {
            if (source && files[source->file_index].uri == cpp_header_uri &&
                (short_name(path).starts_with("_cpp_") || short_name(path).starts_with("jvav_cpp_"))) return;
            const auto space = import_for(entries, path);
            if (!space) return;
            if (!space->empty() && source && (files[source->file_index].uri == cpp_header_uri || files[source->file_index].uri == header_uri)) return;
            json::object item{ { "label", short_name(path) }, { "kind", kind }, { "detail", detail } };
            if (source) attach_completion_documentation(item, source->file_index, definition(*source).span);
            if (space->empty()) result.push_back(std::move(item));
            else imports.push_back({ std::string(*space), std::move(item) });
        };
        auto suggest_cached = [&](const auto& entries, std::string_view path, symbol_id id, bool enclosing) {
            const auto& file = files[id.file_index];
            if (file.uri == cpp_header_uri && (short_name(path).starts_with("_cpp_") || short_name(path).starts_with("jvav_cpp_"))) return;
            const auto space = import_for(entries, path);
            if (!space || (!space->empty() && (file.uri == cpp_header_uri || file.uri == header_uri))) return;
            auto item = file.completions.at(id.index).item;
            if (enclosing) item["detail"] = signature(id, signature_format::declaration);
            if (space->empty()) result.push_back(std::move(item));
            else imports.push_back({std::string(*space), std::move(item)});
        };
        auto suggest_view = [&] {
            if (!matches_completion("view", word)) return;
            const auto docs = instructions.localized("Use `view int*` to read an integer through a pointer and `int* view` to prevent reassignment of the pointer. The two can be combined as `view int* view`. A parameter of type `view (int*)` borrows the pointer itself for the call.");
            result.push_back(json::object{ { "label", "view" }, { "kind", 14 },
                { "documentation", json::object{ { "kind", "markdown" }, { "value", docs } } } });
        };
        const auto value_type = in_template ? template_value_type(*active) : std::nullopt;
        auto type_choices = [&](bool allow_view = false) -> json::value {
            if (allow_view) suggest_view();
            if (allow_view && !machine_body && !layout_operand && !value_type && position == instruction_position::outside)
                suggest_header_imports(imports, result, index, {}, word, true);
            if (insertion.append_matches(result, imports, word))
                return json::object{ { "isIncomplete", true }, { "items", std::move(result) } };
            return std::move(result);
        };

        auto suggest_members = [&](type_symbol type, std::string_view space = {}) {
            if (!is_enum_type(type)) return;
            const auto& entry = declarations.definition(type);
            const auto& node = context.files[entry.file_index].syntax.tree.nodes.at(entry.node_index);
            const auto& decl = std::get<enum_declaration>(node.value);
            for (std::size_t i = 0; i < entry.members.size(); ++i) {
                json::object item{ { "label", entry.members[i] }, { "kind", 20 }, { "detail", entry.name } };
                attach_completion_documentation(item, entry.file_index, decl.members[i]);
                if (!space.empty()) insertion.attach(item, space);
                result.push_back(std::move(item));
            }
        };
        if (call == call_context::feature_query) {
            if (!features.empty()) suggest(declarations.types, features, 13, features);
            return type_choices();
        }
        if (in_mode) {
            const auto path = machine::write_mode_type;
            const auto mode = declarations.types.find(path);
            const auto typed = path_name(prefix.substr(argument->offset));
            if (mode != declarations.types.end() && typed.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.") == typed.npos) {
                const auto dot = typed.rfind('.');
                if (dot == typed.npos) {
                    suggest(declarations.types, path, 13, path);
                    return type_choices();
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
                if (!matches_completion(name, word)) continue;
                result.push_back(json::object{ { "label", name }, { "kind", 7 }, { "detail", std::string(name) + "(N)" } });
            }
            for (const auto& type : builtin_types) {
                if (!matches_completion(type.name, word)) continue;
                result.push_back(json::object{ { "label", type.name }, { "kind", 7 } });
            }
            for (const auto& entry : declarations.scalars) {
                if (!matches_completion(short_name(entry.name), word)) continue;
                if (is_function_pointer(entry.base)) {
                    const auto detail = "using " + std::string(short_name(entry.name)) + " = " + declarations.spelling(entry.base);
                    suggest(declarations.types, entry.name, 7, detail, template_source{ entry.file_index, entry.node_index });
                } else if (!is_native_type(entry.base))
                    suggest(declarations.types, entry.name, 7, entry.name, template_source{ entry.file_index, entry.node_index });
            }
            for (const auto& [path, type] : declarations.types) {
                if (!matches_completion(short_name(path), word)) continue;
                if (!is_native_type(type)) continue;
                const auto& record = declarations.native_definition(type);
                if (!record.closure_environment)
                    suggest(declarations.types, path, is_class_type(type) ? 7 : 22, path, template_source{ record.file_index, record.node_index });
            }
            for (const auto& [path, id] : concept_names) {
                if (!matches_completion(short_name(path), word)) continue;
                const auto& locals = files[id.file_index].locals;
                if (const auto it = locals.find(id.offset); it != locals.end())
                    suggest(concept_names, path, 8, it->second.detail);
            }
            for (const auto& [path, source] : record_templates) {
                if (!matches_completion(short_name(path), word)) continue;
                const auto& record = std::get<native_type_declaration>(definition(source).value);
                suggest(record_templates, path, record.is_class ? 7 : 22, template_header(source), source);
            }
            for (const auto& entry : declarations.enums) {
                if (!matches_completion(short_name(entry.name), word)) continue;
                if (machine_body && short_name(entry.name) == "cpu_feature" && entry.name != features) continue;
                suggest(declarations.types, entry.name, 13, entry.name, template_source{ entry.file_index, entry.node_index });
            }
        }
        auto suggest_enum_members = [&](std::string_view path) {
            const auto found = declarations.types.find(path);
            if (found == declarations.types.end()) return;
            if (const auto space = import_for(declarations.types, path)) suggest_members(found->second, *space);
        };
        auto suggest_namespace = [&](const std::string& qualifier, bool calls_only) {
            if (qualifier.starts_with("cpp.")) suggest_cpp(result, qualifier, word);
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
                if (files[id.file_index].uri == cpp_header_uri &&
                    (short_name(path).starts_with("_cpp_") || short_name(path).starts_with("jvav_cpp_"))) continue;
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
                    if (conflict || selected == context.functions.end() || context[selected->second].name != context[id].name) continue;
                }
                attach_function_documentation(item, id);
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
                if (is_native_type(type) && (!calls_only || !declarations.incomplete(type)))
                    add(path, is_class_type(type) ? 7 : 22);
            for (const auto& [path, source] : record_templates) {
                if (!belongs(path)) continue;
                const auto& record = std::get<native_type_declaration>(definition(source).value);
                result.push_back(json::object{ { "label", short_name(path) }, { "kind", record.is_class ? 7 : 22 },
                                               { "detail", template_header(source) } });
            }
            if (space == "cpp") suggest_cpp(result, {}, word);
            if (!calls_only) for (const auto& entry : declarations.enums) add(entry.name, 13);
            if (machine_body || position != instruction_position::outside) return;
            for (const auto& [path, forms] : context.instructions) {
                if (!belongs(path) || context.functions.contains(path)) continue;
                const json::object item{ { "label", short_name(path) }, { "kind", 3 } };
                for (const auto form : forms) suggest_instruction_calls(result, form, item);
            }
        };
        auto namespace_choices = [&](std::string_view qualifier) -> json::value {
            if (!machine_body && !value_type && position == instruction_position::outside) {
                imports.clear();
                suggest_header_imports(imports, result, index, qualifier, word, false);
                if (insertion.append_matches(result, imports, word))
                    return json::object{ { "isIncomplete", true }, { "items", std::move(result) } };
            }
            return std::move(result);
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
        const bool accepts_expression = layout_operand && (active->layout->name == "sizeof" || active->layout->name == "alignof");
        if (accepts_expression) suggest_view();
        if ((type_operand || in_template) && !accepts_expression && !value_type && (separator == prefix.npos || prefix[separator] != '.')) {
            if (layout_operand && active->layout->name == "offsetof") {
                result.clear();
                imports.clear();
                for (const auto& [name, type] : declarations.types) {
                    if (is_struct_type(type) && !declarations.incomplete(type)) suggest(declarations.types, name, 22, name);
                }
            }
            return type_choices(true);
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
                return namespace_choices(qualifier);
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
                return namespace_choices(qualifier);
            }
            auto in_type = [&](source_span span) { return !value_type && span.offset <= byte && byte <= end_of(span); };
            if (const auto* fun = std::get_if<function_declaration>(&syntax.value)) {
                if (fun->return_type && in_type(*fun->return_type)) return type_choices(true);
                for (const auto& param : fun->parameters) {
                    if (param.type.length && in_type(param.type)) return type_choices(true);
                }
            } else if (const auto* var = std::get_if<variable_declaration>(&syntax.value)) {
                if (var->type && in_type(*var->type)) return type_choices(true);
            } else if (const auto* alias = std::get_if<scalar_declaration>(&syntax.value)) {
                if (in_type(alias->base)) return type_choices(true);
            } else if (const auto* record = std::get_if<native_type_declaration>(&syntax.value); record && record->fields) {
                for (const auto& field : *record->fields) if (in_type(field.type)) return type_choices(true);
            }
        }

        if (!value_type) {
            suggest_view();
            if (header == original && matches_completion("link", word)) {
                const auto& members = std::get<compilation_unit>(tree[tree.root].value).members;
                const auto first = std::ranges::find_if(members, [&](node_id node) {
                    return !std::holds_alternative<namespace_directive>(tree[node].value);
                });
                if (first == members.end() || tree[*first].span.offset >= before_word.size())
                    result.push_back(json::object{ { "label", "link" }, { "kind", 14 } });
            }
            for (const auto keyword : { "namespace", "import", "architecture", "instruction", "enum", "struct", "class", "public", "private", "fun", "static", "unsafe", "mut", "volatile", "nullptr", "pure", "constant_time", "noalloc", "isolated", "noreturn", "nodiscard", "discard", "distinct", "using", "concept", "interface", "type", "is", "in", "where", "requires", "ensures", "noexcept", "try", "throw", "catch", "constexpr", "consteval", "inline", "forceinline", "extern", "val", "var", "if", "else", "match", "while", "do", "for", "break",
                                    "continue", "return", "true", "false" }) {
                if (!matches_completion(keyword, word)) continue;
                result.push_back(json::object{ { "label", keyword }, { "kind", 14 } });
            }
            for (const auto& op : layout_operations) {
                if (!matches_completion(op.name, word)) continue;
                result.push_back(json::object{ { "label", op.name }, { "kind", 14 }, { "detail", op.signature }, { "documentation", instructions.localized(op.description) } });
            }
        }

        // Follow just the scopes enclosing the cursor. A declaration becomes
        // visible after its initializer, and an unbraced body has its own scope.
        std::map<std::string, symbol_id, std::less<>> visible;
        std::optional<symbol_id> enclosing;
        bool instruction_scope = false;
        const bool global_operand = slot && slot->storage == instruction_storage::global;
        auto add_variable = [&](node_id node) {
            const auto& syntax = tree[node];
            const auto* var = std::get_if<variable_declaration>(&syntax.value);
            if (!var || end_of(syntax.span) >= byte) return;
            if (capture && std::ranges::contains(capture->initializers, var->name.offset)) return;
            if (const auto id = unit.symbol_for(node); id && !context[*id].is_implicit_local()) {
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
                    enclosing = id;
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
            if ((!slot && !in_register) || global_operand) add_variable(node);
            visit(visit, node);
        }
        if (!global_operand) suggest_closure_locals(index, byte, visible, [&](node_id body) { visit(visit, body); });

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

        if (!in_register && word.starts_with("__")) return instruction_completions(index, byte, word, instruction_scope);
        if ((slot || in_register) && instruction_scope) {
            json::array operands;
            for (const auto& [name, id] : visible) {
                if (!name.starts_with(word)) continue;
                const auto& item = context[id];
                if (in_register) {
                    if (!register_operand_width(item)) continue;
                    const auto* var = std::get_if<variable_symbol>(&item.value);
                    if (*active->register_position == 0 && (!var || var->read_only)) continue;
                } else if (const auto* param = std::get_if<parameter_symbol>(&item.value)) {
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
            result.push_back(json::object{ { "label", "target" }, { "kind", 6 }, { "detail", "target.supports, target.choose" } });
        }
        // The body being edited can invalidate its own inferred contracts.
        auto detail = [&](symbol_id id) {
            return signature(id, id == enclosing ? signature_format::declaration : signature_format::compact);
        };
        for (const auto& [path, id] : context.constants) {
            if (!matches_completion(short_name(path), word)) continue;
            if (id.file_index != index && !visible.contains(short_name(path)))
                suggest_cached(context.constants, path, id, false);
        }
        for (const auto& [key, id] : context.functions) {
            const auto& path = context[id].name;
            if (!matches_completion(short_name(path), word)) continue;
            const auto& fn = context.function_syntax(id);
            if (fn.is_lambda || fn.owner.length || fn.template_origin || std::get<function_symbol>(context[id].value).default_inputs || (value_type && fn.evaluation == evaluation_policy::ordinary)) continue;
            if (fn.contracts.file_private) {
                if (id.file_index == index) visible.try_emplace(std::string(short_name(path.substr(0, path.find('$')))), id);
                continue;
            }
            if (visible.contains(short_name(path))) continue;
            suggest_cached(context.functions, path, id, id == enclosing);
        }
        if (!machine_body && position == instruction_position::outside) {
            for (const auto& [path, forms] : context.instructions) {
                const auto name = short_name(path);
                if (!matches_completion(name, word)) continue;
                if (visible.contains(name) || context.functions.contains(path)) continue;
                bool ambiguous = false;
                if (unit.scope.lookup_function(context.functions, name, ambiguous) != context.functions.end() || ambiguous) continue;
                const auto space = import_for(context.instructions, path);
                if (!space) continue;
                json::object item{ { "label", name }, { "kind", 3 }, { "detail", "" } };
                if (!space->empty()) insertion.attach(item, *space);
                for (const auto form : forms) suggest_instruction_calls(result, form, item);
            }
        }
        for (const auto& [name, id] : visible) {
            if (!matches_completion(name, word)) continue;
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
            if (kind == 3 && !context.function_overloads(id).empty()) {
                for (const auto overload : context.function_overloads(id)) {
                    json::object entry{ { "label", name }, { "kind", kind }, { "detail", detail(overload) } };
                    attach_function_documentation(entry, overload);
                    result.push_back(std::move(entry));
                }
                continue;
            }
            json::object entry{ { "label", name }, { "kind", kind }, { "detail", detail(id) } };
            if (kind == 3) attach_function_documentation(entry, id);
            describe_callback(entry, binding_type(id));
            result.push_back(std::move(entry));
        }
        if (word.size() >= 2 && std::ranges::contains(unit.scope.imports, "cpp"))
            suggest_cpp(result, {}, word);
        if (!machine_body && !value_type && position == instruction_position::outside)
            suggest_header_imports(imports, result, index, {}, word, false);
        const bool assembly = instruction_scope && statement == original;
        if (capture) {
            auto& choices = capture->choices;
            choices.source = files[index].text;
            choices.names = std::move(result);
            choices.imports = std::move(imports);
            choices.insertion = insertion;
            choices.instructions = instructions;
            if (assembly) choices.scope = unit.scope;
            return nullptr;
        }
        const bool incomplete = insertion.append_matches(result, imports, word);
        if (word == "_") return instruction_completions(index, byte, word, false, std::move(result));
        const bool more_instructions = assembly && instructions.suggest_assembly(result, unit.scope, word, insertion);
        if (incomplete || more_instructions)
            return json::object{ { "isIncomplete", true }, { "items", std::move(result) } };
        return result;
    }

    json::value analysis::request(std::string_view method, const json::value& params, std::optional<header_language>* search) const {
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
            return completions(index, byte, trigger && trigger->is_string() ? std::string_view(trigger->as_string()) : std::string_view{}, nullptr, search);
        }
        if (method == "textDocument/hover") return hover_at(index, byte);
        if (method == "textDocument/definition" && (!headers.dependencies.empty() || !cpp_headers.dependencies.empty())) {
            auto target = header_definition(index, byte);
            if (!target.is_null()) return target;
        }
        const auto* name = found->name_at(byte);
        if (!name) return nullptr;
        if (method == "textDocument/prepareRename") return rename(index, *name, nullptr);
        if (method == "textDocument/rename") return rename(index, *name, &params.at("newName"));

        const auto& target = name->target;
        if (std::holds_alternative<layout_site>(target) || std::holds_alternative<closure_site>(target)) return nullptr;
        if (std::holds_alternative<const assembly_opcode*>(target) || std::holds_alternative<const assembly_register*>(target)) return nullptr;
        if (const auto* access = std::get_if<member_access>(&target)) {
            if (method != "textDocument/definition" || !access->member) return nullptr;
            const auto& pages = builtin_documents();
            const auto page = pages.find(access->receiver);
            if (page == pages.end()) return nullptr;
            return json::object{ { "uri", page->second.uri }, { "range", page->second.ranges.at(access->member) } };
        }
        if (std::holds_alternative<instruction_use>(target) || std::holds_alternative<target_access>(target) || std::holds_alternative<contract_parameter>(target) || std::holds_alternative<const instruction_command*>(target)) return nullptr;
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
