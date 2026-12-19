#include <code_analysis/compilation.h>
#include <code_generation/machine/calls.h>

#include <bit>

namespace mamba::machine {
    std::uint64_t bits_of(const constant_value& constant) {
        if (const auto* flag = std::get_if<bool>(&constant)) return *flag;
        if (const auto* real = std::get_if<double>(&constant)) return std::bit_cast<std::uint64_t>(*real);
        if (const auto* n = std::get_if<std::int32_t>(&constant)) return static_cast<std::uint64_t>(*n);
        return std::get<sized_integer>(constant).low_bits();
    }

    const data_image& object_builder::text(const std::string& bytes, unsigned unit) {
        const auto [it, added] = literals.try_emplace(std::pair{ bytes, unit }, data.size());
        if (added) {
            auto& image = data.emplace_back(".text.literal." + std::to_string(data.size()), bytes, unit);
            image.bytes.append(unit, '\0');
        }
        return data[it->second];
    }

    const data_image* object_builder::global(symbol_id id) const {
        const auto it = globals.find({ id.file_index, id.index });
        return it == globals.end() ? nullptr : &data[it->second];
    }

    static bool append_scalar(std::string& bytes, const constant_value& value, unsigned width) {
        if (std::holds_alternative<std::monostate>(value)) return false;
        std::uint64_t bits = 0;
        if (const auto* pointer = std::get_if<static_address>(&value)) {
            if (pointer->file) return false;
        } else {
            bits = bits_of(value);
        }
        for (unsigned i = 0; i < width; ++i) bytes.push_back(static_cast<char>(bits >> (i * 8)));
        return true;
    }

    bool object_builder::define_globals() {
        for (const auto& source : context.files) {
            const function_body file(source);
            const auto* graph = file.initializer();
            if (!graph) continue;
            // An initializer runs once at module startup. Reject control flow
            // and standalone statements that cannot be represented here.
            const auto& entry = graph->blocks[graph->entry.index];
            const auto* exit = std::get_if<jump>(&entry.terminator);
            if (!exit || exit->target != graph->fallthrough) return false;
            for (const auto node : entry.operations) {
                const auto* declaration = std::get_if<variable_declaration>(&file.syntax.tree[node].value);
                if (!declaration) {
                    const auto* expression = file.expression_for(node);
                    if (expression && (expression->evaluated_void || !std::holds_alternative<std::monostate>(expression->constant))) continue;
                    return false;
                }
                const auto id = *file.symbol_for(node);
                const auto& variable = std::get<variable_symbol>(context[id].value);
                const auto type = *variable.type;
                const auto element = is_fixed_array(type) ? fixed_element(type) : type;
                const auto layout = context.declarations.layout_of(element);
                if (!layout.size || (is_struct_type(element) && value_components(context, element).empty())) return false;
                const auto bytes = layout.size;
                std::string initial;
                bool writable = !variable.read_only;
                if (is_fixed_array(type)) {
                    const auto& array = std::get<array_expression>(file.syntax.tree[declaration->initializer].value);
                    for (const auto item : array.elements) {
                        if (!append_scalar(initial, file.expression_for(item)->converted_constant(), bytes)) return false;
                    }
                    initial.resize(fixed_length(type) * bytes, '\0');
                } else if (is_struct_type(type) || !append_scalar(initial, file.expression_for(declaration->initializer)->converted_constant(), bytes)) {
                    initial.resize(bytes, '\0');
                    writable = true;
                    initializers.push_back(id);
                }
                globals.emplace(std::pair{ id.file_index, id.index }, data.size());
                data.emplace_back(".global." + std::to_string(id.file_index) + "." + std::to_string(id.index), std::move(initial), static_cast<unsigned>(layout.alignment), writable);
            }
        }
        return true;
    }
}
