#include "discovery.h"

#include <messages.h>

#include <algorithm>
#include <set>

namespace mamba::proof {
    namespace {
        using enum token_kind;

        // One exclusive value, no overlapping storage and no user-provided
        // invariants. Ordinary fields can be modeled by independent words.
        bool transition(const function& fn) {
            if (fn.arity() != 1 || !is_struct_type(fn.type(0)) || fn.signature.return_type != type_symbol::void_type ||
                std::get<parameter_symbol>(fn.parameter(0).value).borrow != borrow_kind::mut ||
                fn.syntax.external() || !fn.syntax.body() || fn.syntax.unsafe_call || fn.syntax.is_lambda ||
                fn.syntax.template_origin || !fn.syntax.patterns.empty() || fn.signature.variadic || fn.signature.noreturn ||
                fn.syntax.contracts.constant_time || !fn.syntax.contracts.conditions.empty() || !fn.syntax.contracts.ownership.empty() ||
                !fn.syntax.contracts.memory.empty() || !fn.well_formed()) return false;
            const auto& record = fn.context.declarations.native_definition(fn.type(0));
            if (record.is_union || record.invalid_layout || record.fields.empty() || record.fields.size() > 16) return false;
            return std::ranges::all_of(record.fields, [](const auto& field) {
                return field.second == type_symbol::boolean || (is_integer(field.second) && integer_width(field.second) <= 64);
            });
        }

        bool same(const arguments& x, const arguments& y) {
            return std::ranges::equal(x, y, [](const auto& a, const auto& b) {
                return a.signed_type == b.signed_type && a.digits == b.digits;
            });
        }

        struct update {
            arguments fields;
            std::set<std::size_t> writes;
            bool effects = false;
        };

        const block_statement& body(const function& fn) {
            const auto* block = std::get_if<block_statement>(&fn.file.syntax.tree[*fn.syntax.body()].value);
            if (!block || block->requires_constant || block->architecture_scope) throw incomplete::unsupported;
            return *block;
        }

        bool parameter(const function& fn, node_id id) {
            return std::holds_alternative<name_expression>(fn.file.syntax.tree[id].value) && fn.file.symbol_for(id) == fn.signature.parameters[0];
        }

        std::optional<std::size_t> field(const function& fn, node_id node) {
            if (!std::holds_alternative<qualified_name_expression>(fn.file.syntax.tree[node].value) ||
                fn.file.symbol_for(node) != fn.signature.parameters[0]) return {};
            const auto* target = fn.file.expression_for(node);
            if (!target || target->scalar || !target->operation || target->operation->operation != dot ||
                target->operation->operand_type != fn.type(0)) return {};
            return target->operation->field_index;
        }
    }

    struct state_proof {
        const function& root;
        integers math{ 60000 };
        unsigned remaining = 640;

        arguments inputs() {
            const auto& record = root.context.declarations.native_definition(root.type(0));
            arguments values;
            for (std::size_t j = 0; j < record.fields.size(); ++j) {
                auto bits = constant(record.fields[j].second, 0);
                for (std::size_t i = 0; i < bits.width(); ++i) bits.digits[i] = math.input(i * record.fields.size() + j);
                values.push_back(std::move(bits));
            }
            return values;
        }

        void call(const function& fn, update& current, node_id node, const call_expression& call, unsigned depth) {
            const auto id = fn.file.symbol_for(node);
            if (!id || call.instruction != instruction_kind::none || call.invoke_value || call.defaults_used ||
                fn.file.indirect_calls.contains(node.index)) throw incomplete::unsupported;
            const function callee(fn.context, *id);
            if (call.arguments.size() == 1 && parameter(fn, call.arguments[0]) && transition(callee) && callee.type(0) == fn.type(0)) {
                execute(callee, current, depth + 1);
                return;
            }
            // A notification can leave the local state unchanged while
            // making a second execution observable. Never discard such a call.
            if (call.arguments.size() != callee.arity()) throw incomplete::unsupported;
            for (std::size_t i = 0; i < call.arguments.size(); ++i) {
                const auto arg = call.arguments[i];
                const auto& param = std::get<parameter_symbol>(callee.parameter(i).value);
                if (param.borrow == borrow_kind::mut || (!fn.is_literal(arg) && !parameter(fn, arg) && !field(fn, arg)))
                    throw incomplete::unsupported;
            }
            current.effects = true;
        }

        void execute(const function& fn, update& current, unsigned depth, std::optional<node_id> skip = {}) {
            if (depth >= 8) throw incomplete::cycle;
            const auto& code = body(fn).statements;
            const auto& tree = fn.file.syntax.tree;
            const arguments empty;
            execution query(math, fn);
            query.bounded_calls = true;
            const execution::frame scope{ fn, empty, 0, nullptr, &current.fields };
            execution::path state{ {}, 1, {} };
            for (auto stmt : code) {
                if (!remaining) throw incomplete::budget;
                --remaining;
                if (skip && skip->index == stmt.index) continue;
                if (const auto* exit = std::get_if<return_statement>(&tree[stmt].value); exit && !exit->expression && stmt.index == code.back().index)
                    break;
                const auto* expr = std::get_if<expression_statement>(&tree[stmt].value);
                if (!expr || expr->requires_constant) throw incomplete::unsupported;
                const auto node = expr->expression;
                if (const auto* invoke = std::get_if<call_expression>(&tree[node].value)) {
                    call(fn, current, node, *invoke, depth);
                    continue;
                }
                const auto* assign = std::get_if<assignment_expression>(&tree[node].value);
                if (!assign) throw incomplete::unsupported;
                const auto index = field(fn, assign->target);
                if (!index || *index >= current.fields.size()) throw incomplete::unsupported;
                const auto type = fn.context.declarations.native_definition(fn.type(0)).fields[*index].second;
                auto& target = current.fields[*index];
                auto value = query.evaluate(scope, state, assign->value, 0);
                if (assign->operation != equals) {
                    const auto* op = fn.file.expression_for(node);
                    if (!op || !op->operation || op->operation->operand_type != type) throw incomplete::unsupported;
                    value = query.operate(scope, node, assign->value, 1, op->operation->operation, target, value);
                }
                target = convert(value, type);
                current.writes.insert(*index);
            }
        }

        update apply(const function& fn, const arguments& initial, std::optional<node_id> skip = {}) {
            update result{ initial, {} };
            execute(fn, result, 0, skip);
            return result;
        }

        void interactions(const arguments& initial, const arguments& first, std::string& laws) {
            std::size_t peers = 0;
            const auto& symbols = root.file.symbols;
            for (std::size_t i = 0; i < symbols.size() && i < 512 && peers < 6; ++i) {
                const auto* sig = std::get_if<function_symbol>(&symbols[i].value);
                if (!sig || sig->parameters.size() != 1 || i == root.id.index ||
                    !std::holds_alternative<function_declaration>(root.file.syntax.tree[sig->declaration].value)) continue;
                const function other(root.context, { root.id.file_index, i });
                if (other.type(0) != root.type(0) || !transition(other)) continue;
                ++peers;
                try {
                    const auto second = apply(other, initial);
                    if (second.effects || second.writes.empty()) continue;
                    const auto ab = apply(other, first);
                    const auto ba = apply(root, second.fields);
                    if (ab.effects || ba.effects) continue;
                    const std::string a(root.name()), b(other.name());
                    if (same(ab.fields, ba.fields)) {
                        laws += "\n    " + root.language()(msg::proof_state_commute, b);
                        if (same(ab.fields, initial)) laws += "\n    " + root.language()(msg::proof_state_inverse, b);
                    } else if (same(ba.fields, first)) {
                        laws += "\n    " + a + "(" + b + "(s)) == " + a + "(s)";
                    }
                } catch (incomplete cause) {
                    if (cause == incomplete::budget) break;
                }
            }
        }
    };

    bool describe_state(const function& fn, report& output) {
        if (!transition(fn)) return false;
        try {
            state_proof proof{ fn };
            const auto initial = proof.inputs();
            const auto first = proof.apply(fn, initial);
            if (first.writes.empty()) return false;
            const auto& language = fn.language();
            const auto& record = fn.context.declarations.native_definition(fn.type(0));
            std::string writes;
            for (const auto i : first.writes) {
                if (!writes.empty()) writes += ", ";
                writes += fn.parameter(0).name + "." + record.fields.at(i).first;
            }
            auto laws = language(msg::proof_state_write, writes);
            const auto twice = proof.apply(fn, first.fields);
            if (same(first.fields, twice.fields)) laws += "\n    " + language(msg::proof_state_idempotent, fn.name());
            if (!first.effects) {
                proof.interactions(initial, first.fields, laws);
                laws += "\n    " + std::string(language(msg::proof_state_effect));
            }
            output.mathematics = language(msg::proof_laws, laws);
            if (first.effects) output.mathematics += "\n\n" + std::string(language(msg::proof_state_retry));
            return true;
        } catch (incomplete) {
            return false;
        }
    }

    bool same_state_update(const function& before, const function& after) {
        if (!transition(before) || !transition(after) || before.type(0) != after.type(0) || before.name() != after.name() ||
            before.file.scope.name != after.file.scope.name || before.parameter(0).name != after.parameter(0).name ||
            before.context.declarations.native_definition(before.type(0)).fields != after.context.declarations.native_definition(after.type(0)).fields)
            return false;
        try {
            state_proof proof{ before };
            const auto initial = proof.inputs();
            const auto left = proof.apply(before, initial);
            const auto right = proof.apply(after, initial);
            return !left.effects && !right.effects && same(left.fields, right.fields);
        } catch (incomplete) {
            return false;
        }
    }

    std::optional<rewrite> redundant_update(const function& fn, std::string_view source) {
        if (!transition(fn)) return {};
        try {
            const auto& tree = fn.file.syntax.tree;
            const auto& code = body(fn).statements;
            if (code.size() < 2 || code.size() > 24) return {};
            const auto original = tree[*fn.syntax.body()].span.text(source);
            if (original.contains("//") || original.contains("/*")) return {};
            state_proof proof{ fn };
            const auto initial = proof.inputs();
            const auto complete = proof.apply(fn, initial);
            if (complete.effects || complete.writes.empty()) return {};
            for (const auto stmt : code) {
                const auto* expr = std::get_if<expression_statement>(&tree[stmt].value);
                if (!expr || !std::holds_alternative<call_expression>(tree[expr->expression].value)) continue;
                const auto target = fn.file.symbol_for(expr->expression);
                if (!target) continue;
                const auto skipped = proof.apply(fn, initial, stmt);
                if (skipped.effects || !same(skipped.fields, complete.fields)) continue;
                auto range = tree[stmt].span;
                const auto start = source.substr(0, range.offset).rfind('\n') + 1;
                const auto end = source.find('\n', range.offset + range.length);
                if (end != std::string_view::npos && source.substr(start, range.offset - start).find_first_not_of(" \t") == std::string_view::npos &&
                    source.substr(range.offset + range.length, end - range.offset - range.length).find_first_not_of(" \t\r") == std::string_view::npos)
                    range = { start, end - start + 1 };
                return rewrite{ range, "", fn.language()(msg::rewrite_idempotent, function_name(fn.context, *target)) };
            }
        } catch (incomplete) {
            return {};
        }
        return {};
    }
} // namespace mamba::proof
