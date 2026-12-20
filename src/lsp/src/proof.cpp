#include <analysis.h>
#include <code_analysis/standard_library.h>
#include <messages.h>

namespace jvav {
    using namespace mamba;

    namespace {
        json::array strings(const std::vector<std::string>& lines) {
            json::array values;
            for (const auto& line : lines) values.emplace_back(line);
            return values;
        }

        json::object comparison_result(std::string_view name, const proof::comparison& comparison) {
            using enum proof::verdict;
            const auto status = comparison.status == equivalent ? "equivalent" :
                                comparison.status == different ? "different" : "unknown";
            json::object result{ { "function", name }, { "status", status }, { "explanation", comparison.explanation } };
            if (const auto& example = comparison.example) {
                json::array inputs;
                for (const auto& input : example->inputs)
                    inputs.push_back(json::object{ { "name", input.name }, { "value", input.value } });
                // Decimal strings preserve 64-bit values in JavaScript clients.
                result["counterexample"] = json::object{ { "inputs", std::move(inputs) }, { "before", example->before },
                                                         { "after", example->after } };
            }
            return result;
        }
    }

    json::value analysis::proof_request(std::size_t index, std::size_t byte, const json::value* previous) const {
        const auto& unit = context.files[index];
        const auto& tree = unit.syntax.tree;
        for (const auto member : std::get<compilation_unit>(tree[tree.root].value).members) {
            const auto& item = tree[member];
            if (byte < item.span.offset || byte >= item.span.offset + item.span.length ||
                !std::holds_alternative<function_declaration>(item.value)) continue;
            const auto id = unit.symbol_for(member);
            if (!id || !std::holds_alternative<function_symbol>(context[*id].value)) continue;
            const auto name = proof::function_name(context, *id);
            if (!previous) {
                const auto report = proof::analyze(context, *id);
                json::object result{
                    { "function", name }, { "signature", signature(*id, signature_format::compact, &report) }, { "ensures", strings(report.ensures) },
                    { "properties", strings(report.properties) }, { "observations", strings(report.observations) },
                    { "limitation", report.limitation }
                };
                if (!report.mathematics.empty()) {
                    result["mathematics"] = report.mathematics;
                    result.at("properties").as_array().emplace_back(report.mathematics);
                }
                if (const auto& bounds = report.complexity) {
                    result["complexity"] = json::object{
                        { "time", bounds->time }, { "auxiliarySpace", bounds->auxiliary_space },
                        { "outputSpace", bounds->output_space }, { "stackDepth", bounds->stack_depth },
                        { "peakHeap", bounds->peak_heap }, { "totalAllocation", bounds->total_allocation }
                    };
                    // Existing clients render observations without knowing the structured fields.
                    result.at("observations").as_array().emplace_back(proof::format_complexity(*bounds));
                }
                return result;
            }

            // Rebind a separate snapshot. This request never writes a file,
            // changes the editor's revision or publishes baseline diagnostics.
            const std::string_view text = previous->as_string();
            if (source_namespace(text) != source_namespace(*files[index].text) ||
                editing_target(text) != editing_target(*files[index].text))
                return comparison_result(name, { proof::verdict::unknown, unit.syntax.language(msg::proof_target_changed) });
            std::vector<std::string_view> sources;
            sources.reserve(files.size());
            for (const auto& file : files) sources.emplace_back(*file.text);
            sources[index] = text;
            const auto baseline = analyze_sources(sources, {}, unit.syntax.language, context.c_calls);
            const auto original = baseline.corresponding_function(context, *id);
            if (!original || original->file_index != index)
                return comparison_result(name, { proof::verdict::unknown, unit.syntax.language(msg::proof_previous_missing) });
            return comparison_result(name, proof::compare(baseline, *original, context, *id));
        }
        return nullptr;
    }
} // namespace jvav
