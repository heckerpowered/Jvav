#pragma once

#include <code_analysis/binding/expressions.h>
#include <code_analysis/binding/machine.h>
#include <code_generation/machine/object.h>
#include <language_pack.h>

#include <array>
#include <initializer_list>
#include <stdexcept>
#include <utility>

namespace mamba::machine {
    class frame_limit : public std::invalid_argument {
    public:
        explicit frame_limit(const language_pack& language);
    };

    using value_id = std::size_t;
    using integer = std::vector<value_id>; // Least significant lane first.

    struct value {
        unsigned bits;
        std::optional<std::uint64_t> literal;
        std::optional<unsigned> slot;
        std::size_t uses = 0;
        std::optional<std::size_t> producer;
    };

    struct operation {
        std::string_view hook;
        value_id result, left;
        std::optional<value_id> right;
        type_symbol input_type, result_type;
        type_symbol count_type = type_symbol::error;
        bool carry_chain = false;
        std::optional<value_id> condition;

        operand_reference input(bool second) const {
            const auto type = second && count_type != type_symbol::error ? count_type : input_type;
            return { second ? *right : left, !is_unsigned_integer(type) };
        }
    };

    // Instruction order and access modes are fixed during selection. A tied
    // operand reads its old value and defines a new one in the same register.
    struct selected_argument {
        std::optional<value_id> input;
        std::optional<value_id> output;
        std::uint64_t immediate = 0;
        std::string_view register_request;
    };

    struct selected_instruction {
        symbol_id function;
        std::string_view role;
        std::vector<selected_argument> arguments;
        bool direct = false;
    };

    struct selected_operation {
        std::string_view hook;
        bool carry_chain;
        std::vector<selected_instruction> instructions;
    };

    struct store_slot {
        value_id source;
        unsigned slot;
        std::optional<value_id> replaced;
    };

    struct frame_array {
        unsigned first_slot;
        unsigned length;
    };

    struct indexed_load {
        frame_array array;
        value_id index, result;
    };

    // These members receive physical register encodings after allocation.
    // The destination, if present, must stay distinct from all inputs for
    // the entire expansion (for example, through an atomic retry loop).
    struct register_action {
        std::string_view member;
        std::optional<value_id> result;
        std::vector<value_id> inputs;
        std::vector<unsigned> immediates;
    };

    struct symbol_address {
        value_id result;
        std::string symbol;
        bool external;
    };

    struct thread_fence {
        value_id order;
    };

    struct label {
        std::size_t index;
    };

    struct branch {
        label target;
        std::optional<value_id> if_zero;
    };

    struct argument_location {
        unsigned position, bits, stack_offset;
        bool floating;
    };

    using call_target = std::variant<std::string, value_id>;

    struct native_call {
        call_target target;
        std::vector<std::pair<value_id, argument_location>> arguments;
        integer results;
        bool floating;
    };

    struct system_call {
        std::vector<value_id> arguments; // Number followed by three or six words.
        value_id result;
    };

    struct native_sequence {
        std::string bytes;
    };

    struct native_frame {
        std::vector<std::pair<unsigned, argument_location>> parameters;
        unsigned outgoing_bytes = 0;
        bool floating = false;
        unsigned call_relocation = 0;
        std::vector<relocation> relocations;
    };

    using control = std::variant<store_slot, indexed_load, register_action, symbol_address, thread_fence, label, branch, native_call, system_call, native_sequence>;
    using selected_step = std::variant<selected_operation, control>;

    struct lane_effects {
        std::set<std::string_view> inputs, outputs;
    };

    struct program {
        const compilation_context& context;
        cpu_feature_set cpu_features;
        unsigned output_slot = 0;
        unsigned frame_slots = 0;
        std::size_t labels = 0;
        std::optional<native_frame> frame;
        std::vector<value> values;
        std::vector<std::variant<operation, selected_instruction, control>> steps;
        integer output;
        bool constant_time = false;

        value_id create(value initial) {
            values.push_back(initial);
            return values.size() - 1;
        }

        void schedule(control action) {
            steps.emplace_back(std::move(action));
        }
    };

    std::int32_t choose_candidate(std::int32_t count);

    class encoder {
        const compilation_context& context;
        const cpu_feature_set& cpu_features;
        const target& machine;
        const language_pack& language;
        bool constant_time;
        std::string image;

    public:
        encoder(const program& code, const target& machine, const language_pack& language) :
            context(code.context), cpu_features(code.cpu_features), machine(machine), language(language),
            constant_time(code.constant_time) {}

        const encoded_hook& lookup(std::string_view role) const;
        unsigned property(std::string_view name, std::initializer_list<unsigned> arguments = {}) const;
        void member(std::string_view name, std::span<const std::uint64_t> arguments);
        void member(std::string_view name, std::initializer_list<std::uint64_t> arguments) { member(name, std::span(arguments)); }
        std::size_t position() const { return image.size(); }
        void append(std::string_view bytes) { image.append(bytes); }
        std::string take() { return std::exchange(image, {}); }
        void patch(std::size_t offset, std::size_t size, std::string_view bytes);
        void emit(const encoded_hook& hook, std::initializer_list<std::uint64_t> arguments, unsigned below = 0);
        void emit(symbol_id function, std::string_view role, std::span<const std::uint64_t> arguments, unsigned below = 0, lane_effects* lane = nullptr);
        std::string finish();
    };

    std::vector<selected_step> select_instructions(program& code, const target& machine, const language_pack& language);
    std::string allocate(program& code, const target& machine, const register_file& registers, const language_pack& language);
    std::string emit_stack(program& code, const target& machine, const stack_layout& layout, const language_pack& language);
}
