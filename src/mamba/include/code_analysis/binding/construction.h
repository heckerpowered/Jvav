#pragma once

#include <code_analysis/binding/access.h>

#include <functional>

namespace mamba::detail {
    // Resolved after lifetime analysis, when the compiler knows whether
    // a value is read, copied, moved or constructed in its final storage.
    struct transfer_effects {
        std::vector<symbol_id> calls;
        bool allocates = false;
    };
    transfer_effects transfer_operations(const compilation_context& context, const bound_expression& value, const syntax_value& syntax);

    // Destroying an owner can invoke user code through a field, a base
    // subobject or the actual payload of an interface or class handle.
    class destructor_index {
        const compilation_context& context;
        std::map<type_symbol, std::vector<symbol_id>> callees;
    public:
        explicit destructor_index(const compilation_context& context) : context(context) {}
        std::span<const symbol_id> lookup(type_symbol type);
    };

    // Initially mark field writes for lifetime analysis. Finalize paths that
    // contain exception handlers once the callee effects are available.
    void check_construction(compilation_context& context, bool after_inference = false);
    inline bool initializes_reference_field(const compilation_context& context, const bound_expression* target) {
        return target && target->initializes_field() && target->operation && is_struct_type(target->operation->operand_type) &&
            context.declarations.native_definition(target->operation->operand_type).reference(target->operation->field_index);
    }

    std::set<type_symbol> required_copies(compilation_context& context);
    using source_lookup = std::function<std::string_view(std::size_t)>;
    void bind_lifetimes(compilation_context& context, const source_lookup& source, std::size_t worker_count = 0);
    void check_lifetime_paths(compilation_context& context);
    void check_references(compilation_context& context);
    // The call site supplies the copy operation only if a non-owning reference is
    // promoted to an owned value somewhere along the call chain.
    using restricted_copies = std::map<const bound_expression*, inaccessible_member>;
    void check_borrow_requirements(compilation_context& context, const restricted_copies& restrictions, std::size_t worker_count = 0);
}
