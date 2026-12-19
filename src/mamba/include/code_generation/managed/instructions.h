#pragma once

#include <code_analysis/assembly.h>
#include <code_generation/managed/module.h>

#include <map>
#include <optional>
#include <span>
#include <unordered_map>

namespace mamba::managed::vm {
    using indices = std::unordered_map<std::size_t, std::size_t>;

    struct local_scopes {
        std::optional<indices> ends;
        bool visible(const syntax_tree& tree, node_id declaration, std::size_t use);
    };

    struct environment {
        managed_target target;
        const compilation_context& context;
        function_body file;
        node_id sequence;
        const indices& slots;
        const indices& globals;
        local_scopes& scopes;
        const std::map<std::string, std::size_t>& functions;
        method& body;

        [[noreturn]] void reject(const assembly_instruction& source, message_id<0> reason) const;
        [[noreturn]] void reject(const assembly_instruction& source, const std::string& reason) const;
    };

    void emit_sequence(const environment& env, const assembly_expression& sequence);
    void append_instruction(method& caller, const vm_instruction& source, std::size_t slots, std::size_t constants, std::size_t labels);

    // JVM category-2 values occupy two words. A CIL native integer is
    // distinct from the fixed-width integers even on a 64-bit host.
    enum class kind {
        i32, i64, f32, f64, native_integer, reference, null_reference, float_array, class_object,
        address, readonly_address, typed_reference, method_pointer, type_handle, field_handle, method_handle
    };
    struct value {
        kind category;
        metadata_type type; // Exact type for references and addresses.
        std::size_t method = 0; // Checked function identity for indirect calls.
        bool operator==(const value&) const = default;

        bool reference() const { return category == kind::reference || category == kind::null_reference || category == kind::float_array || category == kind::class_object; }
        bool integral() const { return category == kind::i32 || category == kind::i64 || category == kind::native_integer; }
        bool numeric() const { return integral() || category == kind::f32 || category == kind::f64; }
        unsigned words() const { return category == kind::i64 || category == kind::f64 ? 2 : 1; }
    };

    value representation(metadata_type type);

    struct operation {
        const assembly_instruction& source;
        const assembly_opcode* description = nullptr;
        vm_instruction encoded{};
        instruction lowered{ opcode::explicit_instruction };
        std::vector<value> parameters{};
        std::optional<kind> temporary_type;
        bool falls_through = true;
        bool readonly_address = false;
        bool tail_call = false;
    };

    enum class slot_space { jvm, arguments, locals };

    struct binder {
        const environment& env;
        const std::unordered_map<std::string_view, std::size_t>& labels;
        std::map<std::size_t, kind>& temporary_types;
        operation& op;
        const std::string_view name = op.description->mnemonic;
        const std::span<const std::string> args = std::span(op.source.operands).subspan(op.source.mnemonic == "wide");

        [[noreturn]] void reject(message_id<0> reason) const { env.reject(op.source, reason); }
        std::optional<std::size_t> named_slot() const;
        void arity(std::size_t count) const;
        std::int64_t integer(std::string_view text, unsigned bits) const;
        std::uint64_t floating(std::string_view text, unsigned bits) const;
        std::size_t literal(constant_value value);
        constant_string text(std::string_view spelling) const;
        metadata_type type(std::string_view spelling) const;
        std::size_t label(std::string_view spelling) const;
        void branch(unsigned width, bool conditional);
        void require_unrestricted_value(const symbol& item) const;
        void require_writable(const symbol& item) const;
        type_symbol local(std::string_view spelling, slot_space space, slot_access access, std::int32_t increment = 0, std::optional<kind> expected = {});
        void temporary(std::size_t slot, kind expected, slot_access access, std::int32_t increment);
        instruction field(bool store) const;
        instruction call();
        void finish();
        void bind_jvm();
        void bind_cil();
        void bind_token();
    };

    void bind_prefixes(const environment& env, std::span<operation> code);

    struct stack_state {
        std::vector<value> values;
        std::size_t height = 0;
        std::unordered_map<std::size_t, value> initialized;
    };

    struct verifier {
        const environment& env;
        const operation& op;
        stack_state& stack;
        std::string_view name = op.source.mnemonic;

        [[noreturn]] void mismatch() const;
        value pop();
        void pop(value expected);
        void pop(kind expected) { pop(value{ expected }); }
        void push(value item);
        void push(kind category) { push(value{ category }); }
        metadata_type array();
        void temporary(const local_access& access);
        void apply();
        void verify_jvm();
        void verify_cil();
    };
} // namespace mamba::managed::vm
