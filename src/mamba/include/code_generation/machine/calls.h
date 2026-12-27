#pragma once

#include <code_generation/machine/program.h>

namespace mamba::machine {
    struct argument_layout {
        std::vector<argument_location> locations;
        unsigned stack_bytes = 0;
        bool indirect_result = false;
    };

    // Metadata members belong to the selected architecture. A caller and
    // callee must classify the same fixed parameter list identically.
    argument_layout classify_arguments(const encoder& metadata, const language_pack& language, std::span<const type_symbol> types);

    // Single-register representation at the native call boundary. Text
    // and records are decomposed separately for calls within one object.
    type_symbol register_type(type_symbol type);
    std::vector<type_symbol> value_components(const compilation_context& context, type_symbol type);
    std::uint64_t bits_of(const constant_value& constant);

    struct function_request {
        symbol_id function;
        std::size_t instance;
    };

    class object_builder {
        const compilation_context& context;
        std::set<std::pair<std::string, std::size_t>> requested;
        std::map<std::string_view, std::size_t, std::less<>> inline_order;
        std::map<std::pair<std::size_t, std::size_t>, std::size_t> globals;
        std::map<std::pair<std::string, unsigned>, std::size_t> literals;

    public:
        std::vector<function_request> pending;
        std::vector<data_image> data;
        std::vector<symbol_id> initializers;
        std::optional<symbol_id> wrapped_body;

        explicit object_builder(const compilation_context& context);
        bool define_globals();
        const data_image* global(symbol_id id) const;
        const data_image& text(const std::string& bytes, unsigned unit);
        bool inline_call(symbol_id caller, symbol_id callee) const;
        std::string reference(symbol_id function, std::size_t instance);
        void discard_references_since(std::size_t first);
    };
}
