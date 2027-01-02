#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/operations.h>
#include <code_analysis/assembly.h>
#include <code_analysis/binding/native_faults.h>
#include <code_analysis/parser/syntax_children.h>
#include <code_analysis/proof.h>
#include <code_analysis/binding/construction.h>
#include <code_analysis/binding/value_sources.h>
#include <code_analysis/flow/closures.h>
#include <messages.h>

#include "file_jobs.h"
#include "incremental_analysis.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <unordered_map>

namespace mamba {
    exception_domain exception_domain::members(type_symbol type, std::int32_t first, std::int32_t end) {
        if (first >= end) return {};
        return { false, { {type, first}, {type, end} } };
    }

    bool exception_domain::contains(exception_value value) const {
        const auto count = std::ranges::upper_bound(boundaries, value) - boundaries.begin();
        return complement != (count % 2 != 0);
    }

    // Sweep both boundary lists together. Equal endpoints must flip both
    // inputs before testing the output, so adjacent spans stay coalesced.
    static exception_domain combine(const exception_domain& a, const exception_domain& b, auto predicate) {
        bool left = a.complement, right = b.complement;
        bool active = predicate(left, right);
        exception_domain result{ active, {} };
        auto i = a.boundaries.begin(), j = b.boundaries.begin();
        while (i != a.boundaries.end() || j != b.boundaries.end()) {
            const auto point = j == b.boundaries.end() || (i != a.boundaries.end() && *i < *j) ? *i : *j;
            if (i != a.boundaries.end() && *i == point) { left = !left; ++i; }
            if (j != b.boundaries.end() && *j == point) { right = !right; ++j; }
            if (active == predicate(left, right)) continue;
            result.boundaries.push_back(point);
            active = !active;
        }
        return result;
    }

    bool exception_domain::unite(const exception_domain& other) {
        if (other.empty() || *this == other || (complement && boundaries.empty())) return false;
        if (empty()) { *this = other; return true; }
        auto merged = combine(*this, other, [](bool a, bool b) { return a || b; });
        if (*this == merged) return false;
        *this = std::move(merged);
        return true;
    }

    exception_domain exception_domain::intersect(const exception_domain& other) const {
        return combine(*this, other, [](bool a, bool b) { return a && b; });
    }

    exception_domain exception_domain::without(const exception_domain& other) const {
        return combine(*this, other, [](bool a, bool b) { return a && !b; });
    }

    std::optional<exception_value> exception_domain::single() const {
        if (complement || boundaries.size() != 2 || boundaries[0].ordinal + 1 != boundaries[1].ordinal) return {};
        return boundaries.front();
    }

    std::vector<exception_value> exception_domain::expand(const compilation_context& context) const {
        std::vector<exception_value> result;
        if (complement) {
            for_each_exception(context, [&](auto value) { if (contains(value)) result.push_back(value); });
        } else {
            for (std::size_t i = 0; i < boundaries.size(); i += 2)
                for (auto value = boundaries[i]; value.ordinal < boundaries[i + 1].ordinal; ++value.ordinal)
                    result.push_back(value);
        }
        return result;
    }

    void exception_set::insert(exception_value value) {
        if (!fixed.contains(value)) fixed.unite(exception_domain::members(value.type, value.ordinal, value.ordinal + 1));
    }

    bool exception_set::include(std::size_t parameter, exception_source source, const exception_domain& possible) {
        if (possible.empty()) return false;
        for (auto& entry : dependent)
            if (entry.parameter == parameter && entry.source == source) return entry.possible.unite(possible);
        dependent.push_back({ parameter, source, possible });
        return true;
    }

    bool exception_set::unite(const exception_set& other) {
        if (this == &other) return false;
        bool changed = fixed.unite(other.fixed);
        for (const auto& entry : other.dependent) changed |= include(entry.parameter, entry.source, entry.possible);
        return changed;
    }

    exception_set exception_set::restricted(const exception_domain& allowed) const {
        exception_set result;
        result.fixed = fixed.intersect(allowed);
        for (const auto& entry : dependent) result.include(entry.parameter, entry.source, entry.possible.intersect(allowed));
        return result;
    }

    exception_domain exception_set::upper_bound() const {
        auto result = fixed;
        for (const auto& entry : dependent) result.unite(entry.possible);
        return result;
    }

    exception_domain exception_filter(const compilation_context& context, const compilation_unit_result& file, std::optional<node_id> pattern) {
        if (catches_all(file, pattern)) return exception_domain::any();
        const auto* expr = file.expression_for(*pattern);
        if (!expr || !is_enum_type(expr->type)) return {};
        if (const auto* ordinal = std::get_if<std::int32_t>(&expr->constant))
            return exception_domain::members(expr->type, *ordinal, *ordinal + 1);
        return exception_domain::members(expr->type, 0, static_cast<std::int32_t>(context.declarations.definition(expr->type).members.size()));
    }

    exception_range exception_pattern(const compilation_context& context, const compilation_unit_result& file, std::optional<node_id> pattern) {
        if (catches_all(file, pattern)) return { 1, import_failure_code };
        const auto* expr = file.expression_for(*pattern);
        if (!expr || !is_enum_type(expr->type)) return { 1, 0 };
        const auto& type = context.declarations.definition(expr->type);
        const auto first = type.first_exception;
        if (const auto* ordinal = std::get_if<std::int32_t>(&expr->constant)) return { first + *ordinal, first + *ordinal };
        return { first, first + static_cast<std::int32_t>(type.members.size()) - 1 };
    }

    std::int32_t exception_code(const compilation_context& context, exception_value value) {
        if (value.type == type_symbol::void_type) return import_failure_code - value.ordinal;
        return context.declarations.definition(value.type).first_exception + value.ordinal;
    }

    std::string exception_name(const compilation_context& context, exception_value value) {
        if (value == import_failure) return "dynamic_import_error";
        if (value == empty_optional) return "empty_optional";
        if (value == bad_cast) return "bad_cast";
        if (value == check_failure) return "check_failure";
        const auto& type = context.declarations.definition(value.type);
        return type.name + "." + type.members.at(value.ordinal);
    }

    static std::string exception_summary(const compilation_context& context, const exception_set& effects) {
        const auto possible = effects.upper_bound();
        if (possible.complement) return "exception";
        return exception_name(context, possible.boundaries.front());
    }

    std::string_view exception_description(const compilation_context& context, exception_value value) {
        if (value.type != type_symbol::void_type) {
            const auto& type = context.declarations.definition(value.type);
            if (context.module(type.file_index) != "$std") return {};
        }
        struct entry { std::string_view name, text; };
        static constexpr entry messages[] = {
            { "bad_cast", "The value cannot be converted to the requested type." },
            { "check_failure", "A runtime check failed." },
            { "dynamic_import_error", "A required external symbol could not be resolved." },
            { "empty_optional", "An absent optional was accessed." },
#include <exception_messages.inc>
        };
        static_assert(std::ranges::is_sorted(messages, {}, &entry::name));
        const auto name = exception_name(context, value);
        const auto found = std::ranges::lower_bound(messages, name, {}, &entry::name);
        return found != std::end(messages) && found->name == name ? found->text : std::string_view{};
    }

    std::string exception_text(const compilation_context& context, exception_value value, exception_property property) {
        if (property == exception_property::message) {
            const auto text = exception_description(context, value);
            return text.empty() ? exception_name(context, value) : std::string(text);
        }
        if (property == exception_property::name) return exception_name(context, value);
        if (property == exception_property::domain) property = exception_property::type_name;
        if (value.type == type_symbol::void_type)
            return property == exception_property::type_name ? "exception" : exception_name(context, value);
        const auto& type = context.declarations.definition(value.type);
        return property == exception_property::type_name ? type.name : type.members.at(value.ordinal);
    }

    std::optional<exception_value> decode_exception(const compilation_context& context, std::int32_t code) {
        for (auto value : { import_failure, empty_optional, bad_cast, check_failure })
            if (exception_code(context, value) == code) return value;
        const auto& enums = context.declarations.enums;
        for (std::size_t i = 0; i < enums.size(); ++i) {
            if (code < enums[i].first_exception) break;
            const auto ordinal = code - enums[i].first_exception;
            if (static_cast<std::size_t>(ordinal) < enums[i].members.size())
                return exception_value{ static_cast<type_symbol>(first_enum_type + i), ordinal };
        }
        return {};
    }
}

namespace mamba::detail {
    namespace {
        // Resolve the bundled enum once, by name rather than by ordinal. A user
        // enum with the same short name must not change memory access semantics.
        std::optional<fault_access_plan> fault_members(const compilation_context& context) {
            for (const auto& entry : context.declarations.enums) {
                if (entry.name != "std.system.fault.system_fault" || context.module(entry.file_index) != "$std" ||
                    enum_operation(context, entry, "status_domain") != "mapping") continue;
                const auto type = static_cast<type_symbol>(first_enum_type + (&entry - context.declarations.enums.data()));
                auto member = [&](std::string_view name) {
                    const auto it = std::ranges::find(entry.members, name);
                    return exception_value{ type, static_cast<std::int32_t>(it - entry.members.begin()) };
                };
                fault_access_plan plan{ member("in_page_error"), member("unavailable"), member("access_violation"),
                                        member("address_not_mapped"), member("protection_violation"), member("datatype_misalignment"), member("array_bounds_exceeded"),
                                        member("integer_divide_by_zero"), {}, {}, {}, {}, {}, {}, {} };
                exception_set native;
                native.insert(plan.unavailable);
                for (const auto& code : native_fault_codes) {
                    const auto value = member(code.name);
                    if (static_cast<std::size_t>(value.ordinal) < entry.members.size()) native.insert(value);
                }
                plan.native_faults = std::move(native.fixed);
                for (auto value : {plan.page, plan.unavailable, plan.violation, plan.unmapped, plan.protection, plan.alignment, plan.out_of_range, plan.divide_by_zero})
                    if (static_cast<std::size_t>(value.ordinal) >= entry.members.size()) return {};
                return plan;
            }
            return {};
        }

        // Follow the address calculation through projections, without turning
        // the address calculation itself into a read of the containing object.
        unsigned indirect_access(const compilation_context& context, const compilation_unit_result& file, node_id node) {
            auto access = [](type_symbol pointer) {
                return fault_access_plan::memory | (points_to_volatile(pointer) ? fault_access_plan::native : 0u);
            };
            const auto& source = file.syntax.tree[node].value;
            if (!std::holds_alternative<subscript_expression>(source) && !std::holds_alternative<unary_expression>(source) &&
                !std::holds_alternative<name_expression>(source) && !std::holds_alternative<parenthesized_expression>(source)) return 0;
            const auto* target = file.expression_for(node);
            if (!target || target->reference_result || target->initializes_field()) return 0;
            const auto type = target->type;
            const auto& types = context.declarations;
            if (!scalar_array_element(type) && !is_enum_type(type) && !is_distinct_type(type) && !is_pointer(type) &&
                !is_function_pointer(type) && !(is_struct_type(type) && !types.contains_reference(type) &&
                !types.needs_drop(type) && types.trivial_operation(type, lifetime_operation::copy) &&
                types.trivial_operation(type, lifetime_operation::move))) return 0;
            for (;;) {
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    node = group->expression;
                    continue;
                }
                const auto* value = file.expression_for(node);
                if (!value || value->reference_result) return 0;
                if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                    const auto* base = file.expression_for(item->array);
                    if (!base) return 0;
                    if (is_fixed_array(base->type)) {
                        node = item->array;
                        continue;
                    }
                    const auto pointer = is_pointer(base->type) ? base->type : types.span_pointer(base->type);
                    return pointer != type_symbol::error ? access(pointer) : 0;
                }
                const auto* unary = std::get_if<unary_expression>(&syntax);
                if (unary && unary->operation == token_kind::star) {
                    const auto* base = file.expression_for(unary->operand);
                    return base && is_pointer(base->type) ? access(base->type) : 0;
                }
                if (!value->operation || value->operation->operation != token_kind::dot) return 0;
                const auto owner = value->operation->operand_type;
                const auto record = is_struct_pointer(owner) ? pointee(owner) : owner;
                if (!is_struct_type(record) || types.native_definition(record).reference(value->operation->field_index)) return 0;
                if (is_struct_pointer(owner)) return access(owner);
                if (!unary) return 0;
                node = unary->operand;
            }
        }

        void visit_fault_sites(const compilation_context& context, const compilation_unit_result& file, node_id root, auto access, auto call) {
            const auto& tree = file.syntax.tree;
            struct use { node_id node; bool address_only = false; };
            std::vector<use> pending{{root}};
            std::unordered_set<std::size_t> seen[2];
            while (!pending.empty()) {
                const auto [node, address_only] = pending.back();
                pending.pop_back();
                if (node.index >= tree.nodes.size() || !seen[address_only].insert(node.index).second) continue;
                const auto& syntax = tree[node].value;
                if (std::holds_alternative<lambda_expression>(syntax) || std::holds_alternative<function_declaration>(syntax) ||
                    std::holds_alternative<unevaluated_expression>(syntax) || std::holds_alternative<layout_expression>(syntax)) continue;
                const auto* assignment = std::get_if<assignment_expression>(&syntax);
                const auto* bound = file.expression_for(node);
                using fault = fault_access_plan;
                if (std::holds_alternative<assembly_expression>(syntax)) access(node, fault::native);
                if (bound && std::holds_alternative<std::monostate>(bound->constant)) {
                    if (const auto* item = std::get_if<subscript_expression>(&syntax)) {
                        const auto* base = file.expression_for(item->array);
                        if (base && (context.declarations.span_pointer(base->type) != type_symbol::error || is_array_type(base->type)))
                            access(node, fault::bounds);
                    }
                    if (bound->operation && (assignment || std::holds_alternative<binary_expression>(syntax))) {
                        const auto& op = *bound->operation;
                        if (is_integer(op.operand_type) && (op.operation == token_kind::slash || op.operation == token_kind::percent)) access(node, fault::division);
                        if (is_floating(op.operand_type)) access(node, fault::native);
                    }
                    if (assignment || !address_only) {
                        if (auto kinds = indirect_access(context, file, assignment ? assignment->target : node)) access(node, kinds);
                    }
                    const auto* invocation = std::get_if<call_expression>(&syntax);
                    if (invocation && (invocation->instruction == instruction_kind::native_syscall || atomic_instruction(invocation->instruction) ||
                        invocation->instruction == instruction_kind::exchange_acquire || invocation->instruction == instruction_kind::store_release))
                        access(node, fault::native);
                    if (invocation && (invocation->instruction == instruction_kind::none || iteration_instruction(invocation->instruction))) {
                        auto target = [&](symbol_id id) {
                            const auto* fn = std::get_if<function_symbol>(&context[id].value);
                            if (!fn || fn->frame) return;
                            const auto& callee = context.function_syntax(id);
                            if (callee.external() || instruction_body(context, id)) access(node, fault::native);
                            else if (callee.body() && !callee.resumable() && !callee.dynamic_dispatch &&
                                callee.machine_target.empty() && !callee.contracts.constant_time &&
                                !callee.is_instruction && !context.runtime_instances(id).empty()) call(node, id);
                        };
                        if (file.indirect_calls.contains(node.index)) {
                            // Closure lowering turns this producer family into
                            // direct calls. Raw pointers retain the native ABI.
                            const closure_plan::family* family = nullptr;
                            if (const auto& layout = context.closure_layouts) {
                                const auto& calls = layout->units[file.scope.file_index].calls;
                                if (const auto it = calls.find(node.index); it != calls.end()) family = &layout->families[it->second];
                            }
                            if (family && !family->native_use && !family->producers.empty()) {
                                for (const auto& producer : family->producers) target(producer.function);
                            } else access(node, fault::native);
                        } else if (const auto id = file.symbol_for(node)) {
                            target(*id);
                            const auto* fn = std::get_if<function_symbol>(&context[*id].value);
                            if (fn && invocation->method && !invocation->super_call && context.function_syntax(*id).modifiers.dispatch())
                                for (const auto& [type, witness] : fn->dispatch_targets) target(witness);
                        }
                    }
                }
                // Computing a place does not load its contents. Its index and
                // any pointer used to reach it still need normal evaluation.
                if (assignment) {
                    pending.push_back({assignment->target, true});
                    pending.push_back({assignment->value});
                } else if (const auto* group = std::get_if<parenthesized_expression>(&syntax)) {
                    pending.push_back({group->expression, address_only});
                } else if (const auto* unary = std::get_if<unary_expression>(&syntax); unary &&
                           (unary->operation == token_kind::ampersand || (bound && bound->operation &&
                            bound->operation->operation == token_kind::dot && is_struct_type(bound->operation->operand_type)))) {
                    pending.push_back({unary->operand, true});
                } else {
                    visit_children(syntax, [&](node_id child) { pending.push_back({child}); });
                }
            }
        }

    }

    // Walk outwards from explicit handlers, then backwards from actual
    // fault sites. A cycle with no such operation needs no alternate entry.
    void plan_fault_accesses(compilation_context& context) {
        const auto faults = fault_members(context);
        for (auto& file : context.files) file.fault_accesses.reset();
        if (!faults) return;
        auto plan = [&](std::size_t index) -> fault_access_plan& {
            auto& slot = context.files[index].fault_accesses;
            if (!slot) slot = *faults;
            return *slot;
        };
        struct edge { std::size_t file; node_id site; std::optional<symbol_id> caller; };
        using incoming = std::unordered_map<std::size_t, std::vector<edge>>;
        std::vector<incoming> callers(context.files.size());
        std::deque<symbol_id> pending, needed;
        auto link = [&](symbol_id target, edge from) {
            auto& edges = callers[target.file_index][target.index];
            if (edges.empty()) pending.push_back(target);
            edges.push_back(from);
        };
        auto require = [&](symbol_id id, unsigned kinds) {
            auto& known = plan(id.file_index).functions[id.index];
            if (kinds & ~known) needed.push_back(id);
            known |= kinds;
        };
        auto invalid = [](const compilation_unit_result& file) {
            return file.syntax.has_errors() || std::ranges::any_of(file.binding_diagnostics, [](const auto& d) { return d.severity == diagnostic_severity::error; });
        };
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            auto& file = context.files[i];
            if (!file.syntax.has_exception_syntax || invalid(file)) continue;
            for (const auto& syntax : file.syntax.tree.nodes) {
                const auto* attempt = std::get_if<try_expression>(&syntax.value);
                if (!attempt) continue;
                bool enabled = false;
                for (const auto& handler : attempt->handlers) {
                    bool protects = false;
                    handler.for_each_pattern([&](auto pattern) {
                        const auto* bound = pattern ? file.expression_for(*pattern) : nullptr;
                        if (bound && bound->type == faults->page.type) protects = true;
                    });
                    if (!protects) continue;
                    enabled = true;
                    if (handler.resume && handler.saved) {
                        const auto saved = std::get<variable_declaration>(file.syntax.tree[*handler.saved].value).initializer;
                        plan(i).guard_retries.emplace(handler.resume->index, saved);
                    }
                }
                if (enabled) {
                    auto access = [&](node_id site, unsigned kinds) { plan(i).sites[site.index] |= kinds; };
                    auto call = [&](node_id site, symbol_id target) { link(target, {i, site, {}}); };
                    visit_fault_sites(context, file, attempt->body, access, call);
                }
            }
        }
        while (!pending.empty()) {
            const auto id = pending.front();
            pending.pop_front();
            const auto& file = context.files[id.file_index];
            if (invalid(file)) continue;
            auto access = [&](node_id site, unsigned kinds) {
                if (kinds & fault_access_plan::memory) plan(id.file_index).inherited_operations.insert(site.index);
                require(id, kinds);
            };
            auto call = [&](node_id site, symbol_id target) { link(target, {id.file_index, site, id}); };
            visit_fault_sites(context, file, *context.function_syntax(id).body(), access, call);
        }
        while (!needed.empty()) {
            const auto id = needed.front();
            needed.pop_front();
            const auto kinds = plan(id.file_index).functions.at(id.index);
            for (const auto& edge : callers[id.file_index].at(id.index)) {
                auto& sites = plan(edge.file);
                if (edge.caller) {
                    sites.inherited_calls.insert(edge.site.index);
                    require(*edge.caller, kinds);
                } else {
                    sites.calls.insert(edge.site.index);
                    sites.sites[edge.site.index] |= kinds;
                }
            }
        }
    }

    namespace {
        // The producer set is stable for one propagation pass. Exception sets
        // keep growing, so cache only IDs and always read their live effects.
        class coroutine_producers {
            const compilation_context& context;
            std::optional<std::span<const symbol_id>> indexed;
            std::optional<std::vector<symbol_id>> ids;

        public:
            explicit coroutine_producers(const compilation_context& context, std::optional<std::span<const symbol_id>> indexed = {}) : context(context), indexed(indexed) {}

            std::span<const symbol_id> all() {
                if (indexed) return *indexed;
                if (!ids) {
                    ids.emplace();
                    for (const auto& [name, id] : context.functions)
                        if (context.function_syntax(id).resumable()) ids->push_back(id);
                }
                return *ids;
            }
        };

        struct exception_dependencies {
            std::vector<symbol_id> callees;
            bool filtered = false;
            bool handled = false;
        };

        // A call and its argument evaluations share a surrounding handler list.
        // Each catch body starts outside the try it handles.
        class exception_analysis {
            const compilation_context& context;
            const compilation_unit_result& file;
            coroutine_producers& producers;
            exception_dependencies* dependencies;
            std::optional<type_symbol> allocation_error;

            // A handler can be reached from several throwing blocks. Remember
            // only the values left after all preceding handlers have matched.
            mutable std::unordered_map<std::size_t, exception_set> caught;
            mutable std::unordered_map<std::size_t, exception_set> saved_faults;
            mutable std::size_t changes = 0;

            bool match(std::optional<node_id> pattern, exception_set& raised, std::optional<node_id> saved = {}) const {
                const auto filter = exception_filter(context, file, pattern);
                auto hit = raised.restricted(filter);
                if (hit.empty()) return false;
                if (dependencies) dependencies->handled = true;
                if (pattern && std::holds_alternative<caught_value>(file.syntax.tree[*pattern].value) && caught[pattern->index].unite(hit)) ++changes;
                if (saved && caught[saved->index].unite(hit)) ++changes;
                raised = raised.restricted(exception_domain::any().without(filter));
                return true;
            }

            // A guard retry retains its origin. An explicit throw of the
            // bound value, in contrast, is always a language exception.
            bool match_handler(std::optional<node_id> pattern, exception_set& raised, exception_set& faults, std::optional<node_id> saved = {}) const {
                const bool ordinary = match(pattern, raised, saved);
                if (faults.empty() || !file.fault_pattern(pattern)) return ordinary;
                const auto hit = faults.restricted(exception_filter(context, file, pattern));
                if (!match(pattern, faults)) return ordinary;
                if (saved) {
                    caught.try_emplace(saved->index);
                    if (saved_faults[saved->index].unite(hit)) ++changes;
                }
                return true;
            }

            std::optional<std::size_t> parameter(symbol_id id) const {
                const auto* input = std::get_if<parameter_symbol>(&context[id].value);
                if (!input || input->reference || input->borrow == borrow_kind::mut) return {};
                const auto& parameters = std::get<function_symbol>(context[input->function].value).parameters;
                const auto found = std::ranges::find(parameters, id);
                if (found == parameters.end()) return {};
                return static_cast<std::size_t>(found - parameters.begin());
            }

            std::optional<node_id> immutable_initializer(symbol_id id) const {
                if (id.file_index != file.scope.file_index) return {};
                const auto* local = std::get_if<variable_symbol>(&context[id].value);
                if (!local || !local->read_only || local->reassigned || local->alias()) return {};
                const auto* decl = std::get_if<variable_declaration>(&file.syntax.tree[local->declaration].value);
                if (!decl) return {};
                return decl->initializer;
            }

            node_id origin(node_id node) const {
                for (;;) {
                    if (const auto* group = std::get_if<parenthesized_expression>(&file.syntax.tree[node].value)) {
                        node = group->expression;
                        continue;
                    }
                    if (!std::holds_alternative<name_expression>(file.syntax.tree[node].value)) return node;
                    const auto id = file.symbol_for(node);
                    if (!id) return node;
                    const auto next = immutable_initializer(*id);
                    if (!next || next->index >= node.index) return node;
                    node = *next;
                }
            }

            std::optional<symbol_id> producer(node_id node, exception_source source) const {
                if (source == exception_source::completion) {
                    const auto id = file.symbol_for(node);
                    if (id && std::holds_alternative<function_symbol>(context[*id].value) && context.function_syntax(*id).asynchronous) return id;
                    return {};
                }
                if (const auto it = file.closures.find(node.index); it != file.closures.end()) return it->second.function;
                if (const auto it = file.function_addresses.find(node.index); it != file.function_addresses.end()) return it->second;
                if (const auto* input = file.expression_for(node); input && is_struct_type(input->type)) {
                    const auto& record = context.declarations.native_definition(input->type);
                    if (record.closure_signature != type_symbol::error)
                        return context.files[record.file_index].closures.at(record.node_index).function;
                }
                return {};
            }

            // Parameter indices are relative to the callee. Rebind them to
            // this call before merging, preserving filters from inner catches.
            void include_call(symbol_id id, exception_set& result, const call_expression* call = nullptr) const {
                if (dependencies) dependencies->callees.push_back(id);
                const auto& effects = std::get<function_symbol>(context[id].value).exceptions;
                result.fixed.unite(effects.fixed);
                for (const auto& term : effects.dependent) {
                    if (dependencies) dependencies->filtered = true;
                    if (!call || term.parameter >= call->arguments.size()) {
                        result.fixed.unite(term.possible);
                        continue;
                    }
                    const auto arg = origin(call->arguments[term.parameter]);
                    if (term.source == exception_source::argument) {
                        exception_set actual;
                        thrown(arg, actual);
                        result.unite(actual.restricted(term.possible));
                        continue;
                    }
                    if (const auto binding = file.symbol_for(arg); binding && std::holds_alternative<name_expression>(file.syntax.tree[arg].value)) {
                        if (const auto index = parameter(*binding)) {
                            result.include(*index, term.source, term.possible);
                            continue;
                        }
                    }
                    if (const auto target = producer(arg, term.source)) {
                        if (term.source == exception_source::completion) {
                            exception_set actual;
                            include_call(*target, actual, std::get_if<call_expression>(&file.syntax.tree[arg].value));
                            result.unite(actual.restricted(term.possible));
                            continue;
                        }
                        if (dependencies) dependencies->callees.push_back(*target);
                        const auto& actual = std::get<function_symbol>(context[*target].value).exceptions;
                        result.fixed.unite(actual.upper_bound().intersect(term.possible));
                    } else result.fixed.unite(term.possible);
                }
            }

            void include_producers(std::optional<symbol_id> binding, exception_source source, const exception_set& candidates, exception_set& result) const {
                if (dependencies) dependencies->filtered = true;
                // Named indirect calls keep a binding instead of a receiver
                // expression. Follow the same immutable copies as origin().
                if (binding) {
                    if (const auto init = immutable_initializer(*binding)) {
                        const auto input = origin(*init);
                        if (std::holds_alternative<name_expression>(file.syntax.tree[input].value)) binding = file.symbol_for(input);
                    }
                }
                if (binding) {
                    if (const auto index = parameter(*binding)) {
                        result.include(*index, source, candidates.upper_bound());
                        return;
                    }
                }
                result.unite(candidates);
            }

        public:
            exception_analysis(const compilation_context& context, const compilation_unit_result& file, coroutine_producers& producers, exception_dependencies* dependencies = nullptr, evaluation_policy evaluation = evaluation_policy::ordinary)
                : context(context), file(file), producers(producers), dependencies(dependencies),
                  allocation_error(evaluation == evaluation_policy::immediate ? std::nullopt : context.allocation_error) {}

            void include_transfer(const bound_expression& value, const syntax_value& syntax, exception_set& result) const {
                const auto effects = transfer_operations(context, value, syntax);
                if (allocation_error && effects.allocates) result.insert({ *allocation_error, 0 });
                for (const auto id : effects.calls) include_call(id, result);
            }

            void include_result_copy(type_symbol type, exception_set& result) const {
                const bound_expression copy{ .type = type, .transfer = value_transfer::copy };
                include_transfer(copy, name_expression{}, result);
            }

            void thrown(node_id node, exception_set& result) const {
                node = origin(node);
                const auto& syntax = file.syntax.tree[node].value;
                if (std::holds_alternative<caught_value>(syntax)) {
                    const auto& sources = caught.contains(node.index) ? caught : file.evaluated.caught_exceptions;
                    if (const auto it = sources.find(node.index); it != sources.end()) {
                        result.unite(it->second);
                        return;
                    }
                }
                if (const auto* call = std::get_if<call_expression>(&syntax); call && call->instruction == instruction_kind::system_error && call->arguments.size() == 2) {
                    thrown(call->arguments.front(), result);
                    return;
                }
                const auto* exception = file.expression_for(node);
                auto possible = exception_domain::any();
                if (exception && is_enum_type(exception->type)) {
                    if (const auto* ordinal = std::get_if<std::int32_t>(&exception->constant)) {
                        result.insert({ exception->type, *ordinal });
                        return;
                    }
                    possible = exception_domain::members(exception->type, 0, static_cast<std::int32_t>(context.declarations.definition(exception->type).members.size()));
                }
                if (const auto id = file.symbol_for(node); id && std::holds_alternative<name_expression>(syntax)) {
                    if (const auto index = parameter(*id)) {
                        result.include(*index, exception_source::argument, possible);
                        return;
                    }
                }
                result.fixed.unite(possible);
            }

            // Only a replaceable owner needs a retained entry in the list of live references.
            bool stable_owner(std::optional<symbol_id> id) const {
                if (!id) return false;
                const auto& binding = context[*id].value;
                if (const auto* param = std::get_if<parameter_symbol>(&binding))
                    return param->borrowed_handle() || (is_array_type(param->type) && !param->by_address());
                const auto* var = std::get_if<variable_symbol>(&binding);
                if (!var || var->reassigned) return false;
                if (var->read_only) return true;
                const auto& tree = context.files[id->file_index].syntax.tree;
                return !std::ranges::contains(std::get<compilation_unit>(tree[tree.root].value).members, var->declaration.index, &node_id::index);
            }

            bool pins_owner(node_id node, bool raw) const {
                while (const auto* group = std::get_if<parenthesized_expression>(&file.syntax.tree[node].value)) node = group->expression;
                const auto* value = file.expression_for(node);
                if (!value) return false;
                if (raw) return (is_class_type(value->type) || is_array_type(value->type)) &&
                    (!std::holds_alternative<name_expression>(file.syntax.tree[node].value) || !stable_owner(file.symbol_for(node)));
                if (const auto* item = std::get_if<subscript_expression>(&file.syntax.tree[node].value))
                    return pins_owner(item->array, true);
                if (!value->operation || value->operation->operation != token_kind::dot || !is_class_type(value->operation->operand_type)) return false;
                if (const auto* field = std::get_if<unary_expression>(&file.syntax.tree[node].value)) return pins_owner(field->operand, true);
                return !stable_owner(file.symbol_for(node));
            }

            void include_allocation(node_id node, const syntax_value& value, const bound_expression& bound, exception_set& result) const {
                const auto error = *allocation_error;
                if (std::holds_alternative<lambda_expression>(value) && is_struct_type(bound.type) &&
                    context.declarations.native_definition(bound.type).memoized) result.insert({ error, 0 });
                const auto* call = std::get_if<call_expression>(&value);
                if (bound.conversion == implicit_conversion::interface_wrap && !is_class_type(bound.type) &&
                    (!context.declarations.inline_erased(bound.type) || context.declarations.polymorphic_base(bound.type))) result.insert({ error, 0 });
                if (const auto* unary = std::get_if<unary_expression>(&value); unary && unary->operation == token_kind::ampersand && pins_owner(unary->operand, false))
                    result.insert({ error, 0 });
                if (call && (call->instruction == instruction_kind::object_address || call->instruction == instruction_kind::span_array) &&
                    call->arguments.size() == 1 && pins_owner(call->arguments.front(), true)) result.insert({ error, 0 });
                if (call && detail::span_view(context.declarations, bound.type)) {
                    for (auto arg : call->arguments) {
                        const auto* input = file.expression_for(arg);
                        if (input && (is_array_type(input->type) || is_class_type(input->type)) && !stable_owner(detail::span_storage_owner(context, file, arg)))
                            result.insert({ error, 0 });
                    }
                }
                if (is_class_type(bound.type) && call && !call->base_init) {
                    // Constructors normally allocate in their synthesized body. An indirect
                    // primary field needs its final address before argument evaluation.
                    const auto id = file.symbol_for(node);
                    if (!id) result.insert({ error, 0 });
                    else if (std::holds_alternative<function_symbol>(context[*id].value)) {
                        const auto& ctor = context.function_syntax(*id);
                        if (ctor.constructor != constructor_kind::none && std::ranges::any_of(ctor.parameters, [&](const auto& parameter) {
                            return parameter.primary_field && context.declarations.indirect_result(context.declarations.native_definition(bound.type).storage_type(*parameter.primary_field));
                        })) result.insert({ error, 0 });
                    }
                    return;
                }
                if (is_array_type(bound.type)) {
                    // A consteval body uses compiler storage. Returning a dynamic
                    // array still materializes a fresh owner at the runtime call.
                    const auto id = call ? file.symbol_for(node) : std::nullopt;
                    if (std::holds_alternative<array_expression>(value) || std::holds_alternative<constant_array>(bound.constant) ||
                        (id && std::holds_alternative<function_symbol>(context[*id].value) && context.function_syntax(*id).evaluation == evaluation_policy::immediate)) {
                        result.insert({ error, 0 });
                        return;
                    }
                }
                if (!std::holds_alternative<std::monostate>(bound.constant)) return;
                const bool concatenate = bound.operation && bound.operation->operation == token_kind::plus && is_text(bound.operation->operand_type);
                const bool copy_view = call && call->instruction == instruction_kind::text_construct && !is_string_view(bound.type) &&
                    !call->arguments.empty() && file.expression_for(call->arguments.front()) && is_string_view(file.expression_for(call->arguments.front())->type);
                if (concatenate || copy_view || (call && call->instruction == instruction_kind::array_construct)) {
                    result.insert({ error, 0 });
                    result.insert({ error, 1 });
                }
            }

            void operation(node_id node, const syntax_value& value, const bound_expression* bound, exception_set& result) const {
                const auto* call = std::get_if<call_expression>(&value);
                if (bound && (bound->transfer == value_transfer::copy || (bound->transfer == value_transfer::copy_payload && call && !call->checked_conversion) || (call && call->base_copy) || (bound->operation && !bound->operation->checked &&
                    bound->operation->dynamic_target != type_symbol::error)))
                    include_transfer(*bound, value, result);
                if (const auto* op = std::get_if<unary_expression>(&value); op && op->operation == token_kind::await_expression) {
                    if (bound && is_struct_type(bound->type)) include_result_copy(bound->type, result);
                    // Direct calls and immutable locals preserve the producer's
                    // inferred effect. An erased handle can carry any producer.
                    const auto input_node = origin(op->operand);
                    if (const auto task = producer(input_node, exception_source::completion))
                        include_call(*task, result, std::get_if<call_expression>(&file.syntax.tree[input_node].value));
                    else if (const auto* input = file.expression_for(op->operand)) {
                        exception_set candidates;
                        for (const auto candidate : producers.all()) {
                            const auto& syntax = context.function_syntax(candidate);
                            if (!syntax.asynchronous) continue;
                            const auto produced = std::get<function_symbol>(context[candidate].value).return_type;
                            // Advancing an async generator publishes its exceptions on a boolean completion.
                            if (produced == input->type || (syntax.yielding && context.declarations.awaited_type(input->type) == type_symbol::boolean))
                                include_call(candidate, candidates);
                        }
                        include_producers(file.symbol_for(input_node), exception_source::completion, candidates, result);
                    }
                }
                if (bound && allocation_error) include_allocation(node, value, *bound, result);
                for (const auto& check : file.checks_for(node)) result.insert(check.failure);
                if (bound && bound->throws_empty) result.insert(empty_optional);
                if (bound && bound->throws_bad_cast) result.insert(bad_cast);
                if (call && !call->checked_conversion) {
                    if (const auto it = file.indirect_calls.find(node.index); it != file.indirect_calls.end() &&
                        is_struct_type(it->second.type) && context.declarations.native_definition(it->second.type).memoized &&
                        bound && is_struct_type(bound->type)) include_result_copy(bound->type, result);
                    // Use the same possible targets as the generated dispatcher,
                    // including callbacks forwarded through parameters and returns.
                    if (const auto& plan = context.closure_layouts; plan && !file.indirect_calls.empty()) {
                        const auto& calls = plan->units[file.scope.file_index].calls;
                        if (const auto it = calls.find(node.index); it != calls.end()) {
                            const auto& family = plan->families[it->second];
                            if (!family.native_use) {
                                exception_set candidates;
                                for (const auto& source : family.producers) include_call(source.function, candidates);
                                const auto& target = file.indirect_calls.at(node.index);
                                auto binding = target.field ? std::nullopt : target.binding;
                                if (!binding && !target.field && !call->arguments.empty()) binding = file.symbol_for(origin(call->arguments.front()));
                                include_producers(binding, exception_source::invocation, candidates, result);
                            }
                        }
                    } else if (const auto indirect = file.indirect_calls.find(node.index); indirect != file.indirect_calls.end() && is_struct_type(indirect->second.type)) {
                        const auto& record = context.declarations.native_definition(indirect->second.type);
                        if (record.closure_signature != type_symbol::error)
                            include_call(context.files[record.file_index].closures.at(record.node_index).function, result);
                    }
                    const auto id = file.symbol_for(node);
                    if (id && std::holds_alternative<function_symbol>(context[*id].value)) {
                        if (!context.function_syntax(*id).resumable()) include_call(*id, result, call);
                        else if (allocation_error) result.insert({ *allocation_error, 0 });
                    }
                }
            }

            void collect(node_id root, exception_set& result, exception_set* faults = nullptr) const {
                std::vector<node_id> pending{ root };
                while (!pending.empty()) {
                    const auto node = pending.back();
                    pending.pop_back();
                    const auto& value = file.syntax.tree[node].value;
                    const auto* bound = file.expression_for(node);
                    if (bound && !std::holds_alternative<std::monostate>(bound->constant)) {
                        if (allocation_error) include_allocation(node, value, *bound, result);
                        continue;
                    }
                    operation(node, value, bound, result);
                    if (faults && file.fault_accesses) file.fault_accesses->include(file.fault_kinds(node), *faults);
                    if (const auto* control = std::get_if<control_expression>(&value)) {
                        if (const auto* graph = file.flow_for(node)) collect(*graph, result, nullptr, faults);
                        else pending.push_back(control->statement);
                    } else if (const auto* exit = std::get_if<return_statement>(&value)) {
                        if (exit->expression) pending.push_back(*exit->expression);
                    } else if (const auto* exit = std::get_if<break_statement>(&value)) {
                        if (exit->expression) pending.push_back(*exit->expression);
                    } else if (const auto* raised = std::get_if<throw_statement>(&value)) {
                        pending.push_back(raised->expression);
                        thrown(raised->expression, result);
                    } else if (const auto* var = std::get_if<variable_declaration>(&value)) {
                        pending.push_back(var->initializer);
                    } else if (const auto* call = std::get_if<call_expression>(&value)) {
                        pending.insert(pending.end(), call->arguments.begin(), call->arguments.end());
                    } else if (const auto* selection = std::get_if<match_statement>(&value)) {
                        selection->for_each_child([&](node_id child) { pending.push_back(child); });
                    } else if (const auto* attempt = std::get_if<try_expression>(&value)) {
                        if (attempt->kind == try_kind::forced || attempt->kind == try_kind::optional) {
                            if (dependencies) dependencies->handled = true;
                            if (faults && file.fault_accesses) {
                                if (dependencies) dependencies->filtered = true;
                                exception_set ignored;
                                collect(attempt->body, ignored, faults);
                            }
                            continue;
                        }
                        if (dependencies) dependencies->filtered = true;
                        exception_set nested, nested_faults;
                        collect(attempt->body, nested, &nested_faults);
                        for (const auto& handler : attempt->handlers) {
                            // A failed guard leaves its candidates for later arms.
                            exception_set remaining, remaining_faults;
                            if (handler.guard) {
                                remaining = nested;
                                remaining_faults = nested_faults;
                            }
                            bool reachable = false;
                            handler.for_each_pattern([&](auto pattern) { reachable |= match_handler(pattern, nested, nested_faults); });
                            if (!reachable) continue;
                            if (handler.guard) {
                                pending.push_back(*handler.guard);
                                const auto* test = file.expression_for(*handler.guard);
                                const auto* known = test ? std::get_if<bool>(&test->constant) : nullptr;
                                if (!known || !*known) {
                                    nested = std::move(remaining);
                                    nested_faults = std::move(remaining_faults);
                                }
                                if (known && !*known) continue;
                            }
                            pending.push_back(handler.body);
                        }
                        result.unite(nested);
                        if (faults) faults->unite(nested_faults);
                    } else if (const auto* op = std::get_if<binary_expression>(&value)) {
                        pending.push_back(op->left);
                        if (op->operation == token_kind::coalesce) {
                            const auto* left = file.expression_for(op->left);
                            if (left && needs_fallback(left->constant) == false) continue;
                            // A successful try? always supplies the outer tag,
                            // even if its payload is itself an empty optional.
                            auto input = op->left;
                            while (const auto* group = std::get_if<parenthesized_expression>(&file.syntax.tree[input].value))
                                input = group->expression;
                            if (const auto* attempt = std::get_if<try_expression>(&file.syntax.tree[input].value);
                                attempt && attempt->kind == try_kind::optional) {
                                if (dependencies) dependencies->filtered = true;
                                exception_set caught;
                                collect(attempt->body, caught);
                                if (caught.empty()) continue;
                            }
                        }
                        pending.push_back(op->right);
                    } else if (const auto* op = std::get_if<unary_expression>(&value)) {
                        pending.push_back(op->operand);
                    } else if (const auto* group = std::get_if<parenthesized_expression>(&value)) {
                        pending.push_back(group->expression);
                    } else if (const auto* assign = std::get_if<assignment_expression>(&value)) {
                        if (!assign->overloaded_compound()) pending.push_back(assign->target);
                        pending.push_back(assign->value);
                    } else if (const auto* item = std::get_if<subscript_expression>(&value)) {
                        pending.push_back(item->array);
                        pending.push_back(item->index);
                    } else if (const auto* array = std::get_if<array_expression>(&value)) {
                        pending.insert(pending.end(), array->elements.begin(), array->elements.end());
                    }
                    // noexcept operands are bound but never executed.
                }
            }

            void save_catches(evaluation_result& evaluation) const {
                for (const auto& [node, values] : caught) evaluation.caught_exceptions.insert_or_assign(node, values);
            }

            void collect(const control_flow_graph& graph, exception_set& result, control_flow_graph* refined = nullptr, exception_set* faults = nullptr) const {
                // A later predecessor can add values to an already visited rethrow.
                std::size_t before;
                do {
                    before = changes;
                    walk(graph, result, refined, faults);
                } while (before != changes);
            }

            void walk(const control_flow_graph& graph, exception_set& result, control_flow_graph* refined, exception_set* escaping_faults) const {
                std::vector<bool> reached(graph.blocks.size());
                std::vector<block_id> pending;
                auto visit = [&](block_id id) {
                    if (!reached[id.index]) pending.push_back(id);
                    reached[id.index] = true;
                };
                visit(graph.entry);
                while (!pending.empty()) {
                    const auto id = pending.back();
                    pending.pop_back();
                    const auto& block = graph.blocks[id.index];
                    exception_set raised, faults;
                    for (const auto node : block.operations) collect(node, raised, &faults);
                    if (block.yielded) collect(*block.yielded, raised, &faults);
                    for (const auto& exit : block.expression_exits) if (exit.target) visit(*exit.target);
                    if (block.loop_exit && std::holds_alternative<unreachable_terminator>(block.terminator)) {
                        const auto* exit = std::get_if<break_statement>(&file.syntax.tree[*block.loop_exit].value);
                        if (exit && exit->expression) collect(*exit->expression, raised, &faults);
                    }
                    if (const auto* edge = std::get_if<jump>(&block.terminator)) {
                        visit(edge->target);
                    } else if (const auto* branch = std::get_if<conditional_jump>(&block.terminator)) {
                        collect(branch->condition, raised, &faults);
                        visit(branch->if_true);
                        visit(branch->if_false);
                    } else if (const auto* exit = std::get_if<return_terminator>(&block.terminator)) {
                        const auto& ret = std::get<return_statement>(file.syntax.tree[exit->statement].value);
                        if (ret.expression) collect(*ret.expression, raised, &faults);
                    } else if (const auto* statement = std::get_if<throw_terminator>(&block.terminator)) {
                        const auto node = statement->expression;
                        collect(node, raised, &faults);
                        thrown(node, raised);
                        if (file.fault_accesses) {
                            const auto& retries = file.fault_accesses->guard_retries;
                            if (auto it = retries.find(node.index); it != retries.end()) faults.unite(saved_faults[it->second.index]);
                        }
                    }
                    if (refined) refined->blocks[id.index].handlers.clear();
                    if (dependencies && !block.handlers.empty()) dependencies->filtered = true;
                    for (const auto& handler : block.handlers) {
                        if (!match_handler(handler.pattern, raised, faults, handler.saved)) continue;
                        visit(handler.target);
                        if (refined) refined->blocks[id.index].handlers.push_back(handler);
                    }
                    result.unite(raised);
                    if (escaping_faults) escaping_faults->unite(faults);
                }
                if (!refined) return;
                for (std::size_t i = 0; i < reached.size(); ++i) {
                    refined->blocks[i].reachable = reached[i];
                    refined->blocks[i].predecessors.clear();
                }
                for (std::size_t i = 0; i < reached.size(); ++i) {
                    refined->blocks[i].for_each_successor([&](block_id target) {
                        refined->blocks[target.index].predecessors.push_back({ i });
                    });
                }
            }
        };
    }

    exception_domain operation_exceptions(const compilation_context& context, const compilation_unit_result& file, node_id node, bool explicit_throw) {
        coroutine_producers producers(context);
        exception_analysis analysis(context, file, producers);
        exception_set raised;
        if (explicit_throw) analysis.thrown(node, raised);
        else {
            analysis.operation(node, file.syntax.tree[node].value, file.expression_for(node), raised);
            // Lifetime analysis still needs the cleanup edges to a local catch.
            if (file.fault_accesses) file.fault_accesses->include(file.fault_kinds(node), raised);
        }
        return raised.upper_bound();
    }

    std::string explain_noexcept(const compilation_context& context, const compilation_unit_result& file, node_id operand, bool nonthrowing) {
        const auto& language = file.syntax.language;
        coroutine_producers producers(context);
        exception_dependencies root;
        exception_set escaping;
        exception_analysis(context, file, producers, &root).collect(operand, escaping);
        // Constant folding can change the visible graph after inference. The
        // recorded answer is authoritative even if a replay sees fewer edges.
        if (escaping.empty() != nonthrowing) return language(nonthrowing ? msg::sayswho_noexcept : msg::sayswho_may_throw);
        std::string text = nonthrowing ? language(msg::sayswho_noexcept) : language(msg::sayswho_escapes, exception_summary(context, escaping));
        std::vector<symbol_id> pending;
        auto append = [&](std::string_view owner, const exception_dependencies& edges) {
            if (edges.handled) text += "\n" + language(msg::sayswho_handled, owner);
            for (const auto id : edges.callees) {
                if (std::ranges::contains(pending, id)) continue;
                if (pending.size() == 16) {
                    text += "\n…";
                    break;
                }
                pending.push_back(id);
                const auto& fn = std::get<function_symbol>(context[id].value);
                const auto& decl = context.function_syntax(id);
                const auto& unit = context.files[id.file_index];
                const auto name = proof::function_name(context, id);
                std::string reason;
                if (!fn.exceptions.dependent.empty()) reason = language(msg::sayswho_dependent);
                else if (!fn.is_noexcept()) reason = language(msg::sayswho_raises, exception_summary(context, fn.exceptions));
                else if (fn.indexed_effects) reason = language(msg::sayswho_indexed);
                else if (decl.declared_noexcept) reason = language(msg::sayswho_declared);
                else if (!fn.dispatch_targets.empty()) reason = language(msg::sayswho_dispatch);
                else if (unit.flow_for(fn.declaration)) reason = language(msg::sayswho_inferred);
                else reason = language(msg::sayswho_signature);
                text += "\n" + language(msg::sayswho_edge, owner, name, reason);
            }
        };
        append("noexcept", root);
        for (std::size_t i = 0; i < pending.size(); ++i) {
            const auto id = pending[i];
            const auto& fn = std::get<function_symbol>(context[id].value);
            const auto& unit = context.files[id.file_index];
            exception_dependencies edges;
            if (const auto* graph = unit.flow_for(fn.declaration); graph && !fn.indexed_effects) {
                exception_set raised;
                exception_analysis(context, unit, producers, &edges, context.function_syntax(id).evaluation).collect(*graph, raised);
            }
            for (const auto& target : fn.dispatch_targets) edges.callees.push_back(target.second);
            append(proof::function_name(context, id), edges);
        }
        return text;
    }

    static void resolve_error_sets(compilation_context& context) {
        struct entry {
            compilation_unit_result& file;
            const error_set_declaration& syntax;
            exception_domain members{};
            std::vector<entry*> users{};
            std::size_t pending = 0;
            bool invalid = false;
        };
        context.error_sets.clear();
        std::map<std::string, entry, std::less<>> entries;
        for (auto& file : context.files) {
            for (const auto& decl : file.syntax.tree.error_sets) {
                const auto name = qualify(file.scope.name, decl.spelling);
                if (context.declarations.types.contains(name) || !entries.emplace(name, entry{file, decl}).second)
                    file.binding_diagnostics.push_back({decl.name, file.syntax.language(msg::duplicate_declaration, decl.spelling)});
            }
        }
        std::deque<entry*> ready;
        for (auto& [name, item] : entries) {
            auto& file = item.file;
            for (const auto& [span, path] : item.syntax.members) {
                bool ambiguous = false;
                const auto alias = file.scope.lookup_type_path(entries, path, ambiguous);
                const auto type = context.declarations.resolve(file.scope, path, ambiguous);
                if (!ambiguous && alias != entries.end() && type == type_symbol::error) {
                    entries.at(alias->first).users.push_back(&item);
                    ++item.pending;
                    continue;
                }
                if (!ambiguous && alias == entries.end() && is_enum_type(type)) {
                    item.members.unite(exception_domain::members(type, 0, static_cast<std::int32_t>(context.declarations.definition(type).members.size())));
                    continue;
                }
                const auto dot = path.rfind('.');
                if (!ambiguous && alias == entries.end() && type == type_symbol::error && dot != path.npos) {
                    const auto owner = context.declarations.resolve(file.scope, std::string_view(path).substr(0, dot), ambiguous);
                    if (!ambiguous && is_enum_type(owner)) {
                        const auto& members = context.declarations.definition(owner).members;
                        const auto it = std::ranges::find(members, std::string_view(path).substr(dot + 1));
                        if (it != members.end()) {
                            const auto ordinal = static_cast<std::int32_t>(it - members.begin());
                            item.members.unite(exception_domain::members(owner, ordinal, ordinal + 1));
                            continue;
                        }
                    }
                }
                item.invalid = true;
                file.binding_diagnostics.push_back({span, file.syntax.language(msg::error_set_member, path)});
            }
            if (!item.pending) ready.push_back(&item);
        }
        while (!ready.empty()) {
            auto& item = *ready.front();
            ready.pop_front();
            for (auto* user : item.users) {
                user->invalid |= item.invalid;
                user->members.unite(item.members);
                --user->pending;
                if (!user->pending) ready.push_back(user);
            }
        }
        for (auto& [name, item] : entries) {
            if (item.pending)
                item.file.binding_diagnostics.push_back({item.syntax.name, item.file.syntax.language(msg::error_set_cycle, item.syntax.spelling)});
            else if (!item.invalid) context.error_sets.emplace(name, std::move(item.members));
        }
    }

    static void propagate_exceptions(compilation_context& context, std::size_t worker_count, std::vector<exception_work>& work, std::optional<std::size_t> consumer, std::span<const unsigned char> static_imports = {}, const incremental_analysis* cache = nullptr, std::optional<std::span<const symbol_id>> resumable = {}) {
        resolve_error_sets(context);
        const bool active = context.allocation_error || std::ranges::any_of(context.files, [](const auto& file) { return file.syntax.has_exception_syntax; });
        // An independent, non-resumable consumer has no external callers,
        // including those through erased coroutine handles. Its callees
        // retain their fixed point. Rebuild its own cycles from empty sets.
        // A changed producer can reach a callback in an otherwise unchanged file.
        if (!active || work.size() != context.files.size() || context.closure_layouts) consumer.reset();
        // Checks live on the bound file, independently of the evaluated flows.
        // Replan the same private call graph whose exceptions we will reseed.
        const auto scope = consumer && cache ? cache->lifetime_files(consumer) : lifetime_scope{};
        plan_fault_accesses(context);
        plan_runtime_checks(context, scope);
        work.resize(context.files.size());
        struct dependencies {
            std::vector<symbol_id> callers;
            bool queued = false;
            bool forwards_all = false;
        };
        // Most symbols are variables, parameters or signatures without a
        // body. Only functions reached by inference need reverse edges.
        std::vector<std::unordered_map<std::size_t, dependencies>> functions(context.files.size());
        std::deque<symbol_id> pending;
        auto enqueue = [&](symbol_id id) {
            auto& entry = functions[id.file_index][id.index];
            if (entry.queued) return;
            entry.queued = true;
            pending.push_back(id);
        };
        // Seed each file independently, then enqueue bodies in declaration
        // order once every callee has its initial exception set.
        auto seed = [&](std::size_t i, const incremental_analysis::saved_evaluation* prior = nullptr) {
            auto& file = context.files[i];
            auto& local = work[i];
            if (!prior) {
                file.evaluated.caught_exceptions.clear();
                local.bodies.clear();
                local.contracts.clear();
                local.queries.clear();
            }
            if (!static_imports.empty() && static_imports[i] && file.control_flow.empty() && !file.syntax.has_exception_syntax) return;
            for (std::size_t j = prior ? prior->symbols : 0; j < file.symbols.size(); ++j) {
                auto* fn = std::get_if<function_symbol>(&file.symbols[j].value);
                if (!fn || fn->indexed_effects) continue;
                fn->exceptions.clear();
                if (context.allocation_error) {
                    const auto* syntax = std::get_if<function_declaration>(&file.syntax.tree[fn->declaration].value);
                    if ((syntax && syntax->resumable()) || fn->frame.allocates())
                        fn->exceptions.insert({ *context.allocation_error, 0 });
                }
                if (context.has_dynamic_imports) {
                    const auto* declaration = std::get_if<function_declaration>(&file.syntax.tree[fn->declaration].value);
                    const auto* external = declaration ? declaration->external() : nullptr;
                    if (external && external->dynamic() && !external->optional() && !external->fallback)
                        fn->exceptions.insert(import_failure);
                }
                if (!active) continue;
                const bool body = file.flow_for(fn->declaration) != nullptr;
                if (body) local.bodies.push_back(j);
                // Only an enqueued body can gain exceptions during propagation.
                if (body || !fn->is_noexcept() || !fn->dispatch_targets.empty()) local.contracts.push_back(j);
            }
            if (!active) return;
            const auto& nodes = file.syntax.tree.nodes;
            for (std::size_t j = prior ? prior->nodes : 0; j < nodes.size(); ++j)
                if (const auto* query = std::get_if<unevaluated_expression>(&nodes[j].value); query && query->query == unevaluated_expression::nonthrowing) local.queries.push_back({ j });
        };
        if (consumer) {
            if (cache && cache->extension) {
                for (const auto& [i, declarations] : cache->extension->declarations) {
                    const auto first = work[i].bodies.size();
                    seed(i, &cache->saved[i]);
                    for (auto j = first; j < work[i].bodies.size(); ++j) enqueue({i, work[i].bodies[j]});
                }
            }
            seed(*consumer);
        } else for_each_file(context, worker_count, seed);
        if (!active) {
            work.clear();
            return;
        }
        const auto first = consumer.value_or(0);
        const auto end = consumer ? first + 1 : work.size();
        for (auto i = first; i < end; ++i)
            for (const auto j : work[i].bodies) enqueue({ i, j });
        // Traverse the same graph for dependencies and exceptions. Implicit
        // copies, supplied defaults and synthesized operators may have no
        // call node in the original source range.
        coroutine_producers producers(context, resumable);
        exception_dependencies edges;
        auto analyze = [&](symbol_id id, dependencies& entry, function_symbol& fn) {
            auto& file = context.files[id.file_index];
            exception_set inferred;
            edges.callees.clear();
            edges.filtered = false;
            for (const auto& [type, witness] : fn.dispatch_targets) {
                edges.callees.push_back(witness);
                const auto& exceptions = std::get<function_symbol>(context[witness].value).exceptions;
                inferred.unite(exceptions);
            }
            // A frame defers exceptions until the caller advances it. Each
            // concrete method can receive any producer of the same type.
            const bool iterator = fn.frame.advances_iterator();
            if (fn.frame.resumes() || fn.frame.copies_value() || fn.frame.joins_all()) {
                const auto receiver = std::get<parameter_symbol>(context[fn.parameters.front()].value).type;
                const bool async = context.declarations.awaited_type(receiver) != type_symbol::error;
                const auto element = context.declarations.handle_argument(receiver, frame_kind::generator_iterator);
                for (const auto candidate : producers.all()) {
                    const auto& syntax = context.function_syntax(candidate);
                    if (async ? !syntax.asynchronous : !syntax.yielding || syntax.asynchronous) continue;
                    if (iterator && element == type_symbol::error) continue;
                    const auto& producer = std::get<function_symbol>(context[candidate].value);
                    if (iterator ? context.declarations.generator_element(producer.return_type) != element : producer.return_type != receiver) continue;
                    edges.callees.push_back(candidate);
                    if (fn.frame.copies_value()) {
                        edges.filtered = true;
                        inferred.include(0, exception_source::completion, producer.exceptions.upper_bound());
                    } else inferred.fixed.unite(producer.exceptions.upper_bound());
                }
            }
            exception_analysis analysis(context, file, producers, &edges, context.function_syntax(id).evaluation);
            if (fn.frame.copies_value() && is_struct_type(fn.return_type)) analysis.include_result_copy(fn.return_type, inferred);
            analysis.collect(*file.flow_for(fn.declaration), inferred);
            const bool changed = fn.exceptions.unite(inferred);
            analysis.save_catches(file.evaluated);
            entry.forwards_all = !edges.filtered;
            for (const auto callee : edges.callees) {
                // All bodies in this revision were enqueued before propagation.
                // Dependencies outside that set already reached a fixed point.
                if (consumer && !functions[callee.file_index].contains(callee.index)) continue;
                auto& callers = functions[callee.file_index][callee.index].callers;
                if (!std::ranges::contains(callers, id)) callers.push_back(id);
            }
            return changed;
        };
        while (!pending.empty()) {
            const auto id = pending.front();
            pending.pop_front();
            auto& entry = functions[id.file_index][id.index];
            entry.queued = false;
            auto& fn = std::get<function_symbol>(context.files[id.file_index].symbols[id.index].value);
            if (!entry.forwards_all && !analyze(id, entry, fn)) continue;
            // A fixed contribution can flow directly to an unfiltered caller.
            // A parameter dependency must be rebound at each call site.
            for (const auto caller : entry.callers) {
                if (caller == id && entry.forwards_all) continue;
                auto& receiver = functions[caller.file_index].at(caller.index);
                if (!fn.exceptions.dependent.empty()) receiver.forwards_all = false;
                if (receiver.forwards_all) {
                    auto& effects = std::get<function_symbol>(context.files[caller.file_index].symbols[caller.index].value).exceptions;
                    if (!effects.unite(fn.exceptions)) continue;
                }
                enqueue(caller);
            }
        }

        // Only Jvav dispatchers can carry exception status. A callback that
        // also crosses a native ABI boundary must still be nonthrowing.
        std::vector<std::set<std::size_t>> dispatched(context.files.size());
        if (const auto& plan = context.closure_layouts) {
            auto record = [&](std::size_t slot) {
                for (const auto& producer : plan->families[slot].producers)
                    dispatched[producer.function.file_index].insert(producer.function.index);
            };
            for (const auto slot : plan->order) record(slot);
            for (const auto slot : plan->captureless) record(slot);
        }
        // Binding clears diagnostics, refined flows and noexcept values on
        // every revision, even in files whose exception sets were retained.
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            auto& file = context.files[i];
            const auto& tree = file.syntax.tree;
            const auto& language = file.syntax.language;
            exception_analysis analysis(context, file, producers);
            // A throwing function has an extra status parameter. Check this
            // only after exception inference across all translation units.
            for (const auto& [node, target] : file.function_addresses) {
                if (!std::get<function_symbol>(context[target].value).is_noexcept())
                    file.binding_diagnostics.push_back({ tree.nodes[node].span, language(msg::function_address_throwing, context[target].name) });
            }
            for (const auto index : work[i].contracts) {
                const auto& symbol = file.symbols[index];
                const auto* fn = &std::get<function_symbol>(symbol.value);
                const auto& declaration = std::get<function_declaration>(tree[fn->declaration].value);
                // A concrete virtual body defines its own exception set. Do
                // not use the union of dispatch targets as the allowed set.
                if (!declaration.modifiers.abstract && !fn->dispatch_targets.empty() && !declaration.declared_noexcept) {
                    exception_set allowed;
                    if (const auto* graph = file.flow_for(fn->declaration)) analysis.collect(*graph, allowed);
                    for (auto [type, target] : fn->dispatch_targets) {
                        const auto& raised = std::get<function_symbol>(context[target].value).exceptions;
                        if (raised.upper_bound().without(allowed.upper_bound()).empty()) continue;
                        auto& owner = context.files[target.file_index];
                        owner.binding_diagnostics.push_back({ context[target].name_span, owner.syntax.language(msg::invalid_override_contract, symbol.name) });
                        break;
                    }
                }
                if (fn->is_noexcept()) continue;
                if (declaration.is_lambda) {
                    // Binding errors in any unit prevent closure analysis. Avoid
                    // diagnosing every unrelated callback as a native boundary.
                    if (!context.closure_layouts || dispatched[i].contains(index)) continue;
                    file.binding_diagnostics.push_back({ symbol.name_span, language(msg::lambda_throw) });
                    file.binding_diagnostics.back().detail = binding_diagnostic::function_effect{binding_diagnostic::function_effect::lambda_exceptions, fn->declaration};
                } else if (declaration.declared_noexcept || !declaration.machine_target.empty()) {
                    file.binding_diagnostics.push_back({ symbol.name_span, language(msg::noexcept_violation, symbol.name, exception_summary(context, fn->exceptions)) });
                    file.binding_diagnostics.back().detail = binding_diagnostic::function_effect{binding_diagnostic::function_effect::exceptions, fn->declaration};
                }
            }
            // Only keep exceptional edges that can actually reach a handler.
            // Preserve the original graph for later incremental revisions.
            for (const auto& [owner, graph] : file.control_flow) {
                if (std::ranges::none_of(graph.blocks, [](const auto& block) { return !block.handlers.empty(); })) continue;
                auto& refined = file.evaluated.flows.emplace(owner, graph).first->second;
                exception_set ignored;
                analysis.collect(graph, ignored, &refined);
            }
            if (const auto* graph = file.flow_for(tree.root)) {
                exception_set escaping;
                analysis.collect(*graph, escaping);
                if (!escaping.empty()) {
                    file.binding_diagnostics.push_back({ tree[tree.root].span, language(msg::uncaught_exception, exception_summary(context, escaping)) });
                    file.binding_diagnostics.back().detail = binding_diagnostic::function_effect{binding_diagnostic::function_effect::top_level_exceptions, tree.root};
                }
            }
            for (const auto node : work[i].queries) {
                const auto* value = file.expression_for(node);
                if (!value) continue;
                exception_set escaping;
                analysis.collect(std::get<unevaluated_expression>(tree[node].value).operand, escaping);
                auto result = *value;
                result.constant = escaping.empty();
                file.evaluated.values.insert_or_assign(node.index, std::move(result));
            }
        }
        check_construction(context, true);
    }

    void infer_exceptions(compilation_context& context, std::size_t worker_count) {
        std::vector<exception_work> work;
        propagate_exceptions(context, worker_count, work, {});
    }

    void infer_exceptions(compilation_context& context, incremental_analysis& cache, std::optional<std::size_t> changed, std::span<const symbol_id> resumable) {
        if (cache.extension) changed = cache.extension->consumer;
        propagate_exceptions(context, changed ? 1 : 0, cache.exceptions, changed, cache.static_imports, &cache, resumable);
    }
}
