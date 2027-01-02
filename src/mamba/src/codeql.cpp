#include "codeql.h"

#include <code_analysis/compilation.h>
#include <code_analysis/parser/syntax_children.h>
#include <messages.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace mamba {
    namespace {
        namespace fs = std::filesystem;

        // CodeQL imports each TRAP file independently. Keep every source in
        // one invocation together so Mamba's cross-file IDs remain unambiguous.
        struct label { std::size_t value; };

        class trap_writer {
            std::ostream& out;
            std::size_t next = 0;

            void field(label id) { out << '#' << std::hex << id.value << std::dec; }
            void field(std::size_t number) { out << number; }
            void field(std::string_view value) {
                // The TRAP string limit is in UTF-8 bytes. Do not split a code point.
                constexpr std::size_t limit = 1 << 20;
                if (value.size() > limit) {
                    auto end = limit;
                    while ((value[end] & 0xc0) == 0x80) --end;
                    value = value.substr(0, end);
                }
                out << std::quoted(value, '"', '"');
            }

        public:
            explicit trap_writer(std::ostream& stream) : out(stream) {}

            label fresh() {
                label id{next++};
                field(id);
                out << "=*\n";
                return id;
            }

            std::vector<label> labels(std::size_t count) {
                std::vector<label> ids;
                ids.reserve(count);
                while (ids.size() < count) ids.push_back(fresh());
                return ids;
            }

            void row(std::string_view relation, auto first, const auto&... rest) {
                out << relation << '(';
                field(first);
                ((out << ',', field(rest)), ...);
                out << ")\n";
            }
        };

        std::string_view node_kind(const syntax_value& value) {
            // Keep the names independent of the compiler's variant indices.
            return std::visit([]<class T>(const T&) -> std::string_view {
#define MAMBA_NODE(type) if constexpr (std::is_same_v<T, type>) return #type;
                MAMBA_NODE(compilation_unit)
                MAMBA_NODE(namespace_directive)
                MAMBA_NODE(scalar_declaration)
                MAMBA_NODE(native_type_declaration)
                MAMBA_NODE(enum_declaration)
                MAMBA_NODE(function_declaration)
                MAMBA_NODE(variable_declaration)
                MAMBA_NODE(block_statement)
                MAMBA_NODE(if_statement)
                MAMBA_NODE(match_statement)
                MAMBA_NODE(while_statement)
                MAMBA_NODE(do_while_statement)
                MAMBA_NODE(for_statement)
                MAMBA_NODE(range_initializer)
                MAMBA_NODE(pack_iteration)
                MAMBA_NODE(fold_marker)
                MAMBA_NODE(invalid_pack)
                MAMBA_NODE(break_statement)
                MAMBA_NODE(continue_statement)
                MAMBA_NODE(return_statement)
                MAMBA_NODE(expression_statement)
                MAMBA_NODE(name_expression)
                MAMBA_NODE(qualified_name_expression)
                MAMBA_NODE(literal_expression)
                MAMBA_NODE(array_expression)
                MAMBA_NODE(subscript_expression)
                MAMBA_NODE(parenthesized_expression)
                MAMBA_NODE(call_expression)
                MAMBA_NODE(throw_statement)
                MAMBA_NODE(unevaluated_expression)
                MAMBA_NODE(caught_value)
                MAMBA_NODE(try_expression)
                MAMBA_NODE(unary_expression)
                MAMBA_NODE(binary_expression)
                MAMBA_NODE(assignment_expression)
                MAMBA_NODE(control_expression)
                MAMBA_NODE(error_expression)
                MAMBA_NODE(null_expression)
                MAMBA_NODE(layout_expression)
                MAMBA_NODE(assembly_expression)
                MAMBA_NODE(default_argument)
                MAMBA_NODE(lambda_expression)
#undef MAMBA_NODE
            }, value);
        }

        void emit_flow(trap_writer& trap, const control_flow_graph& graph, label owner, const std::vector<label>& nodes) {
            const auto blocks = trap.labels(graph.blocks.size());
            auto node = [&](node_id id) { return nodes.at(id.index); };
            for (std::size_t i = 0; i < graph.blocks.size(); ++i) {
                const auto& block = graph.blocks[i];
                const auto id = blocks[i];
                trap.row("jvav_blocks", id, owner, i, block.reachable);
                for (std::size_t j = 0; j < block.operations.size(); ++j)
                    trap.row("jvav_operations", id, j, node(block.operations[j]));

                auto edge = [&](block_id target, std::string_view kind) {
                    trap.row("jvav_edges", id, blocks.at(target.index), kind);
                };
                const auto& end = block.terminator;
                if (const auto* branch = std::get_if<conditional_jump>(&end)) {
                    trap.row("jvav_terminators", id, "branch", node(branch->condition));
                    edge(branch->if_true, "true");
                    edge(branch->if_false, "false");
                } else if (const auto* next = std::get_if<jump>(&end)) {
                    edge(next->target, "jump");
                } else if (const auto* ret = std::get_if<return_terminator>(&end)) {
                    trap.row("jvav_terminators", id, "return", node(ret->statement));
                } else if (const auto* raised = std::get_if<throw_terminator>(&end)) {
                    trap.row("jvav_terminators", id, "throw", node(raised->expression));
                }
                for (const auto& handler : block.handlers) edge(handler.target, "handler");
                for (const auto& exit : block.expression_exits)
                    if (exit.target) edge(*exit.target, "exit");
            }
            trap.row("jvav_entries", owner, blocks.at(graph.entry.index));
        }

        class extractor {
            trap_writer trap;
            const compilation_context& context;
            std::map<std::pair<std::size_t, std::size_t>, label> symbols;
            std::map<std::pair<type_symbol, std::optional<std::size_t>>, label> types;

            std::string type_name(type_symbol type) const {
                if (is_machine_record(type)) return context.record(type).syntax.id.text;
                const auto result = context.declarations.deferred_result(type);
                if (result != type_symbol::error) return "defer " + type_name(result);
                return context.declarations.spelling(type);
            }

            void emit_type(label entity, type_symbol type, std::optional<std::size_t> scalar) {
                if (type == type_symbol::error) return;
                auto [it, inserted] = types.try_emplace({type, scalar});
                if (inserted) {
                    it->second = trap.fresh();
                    trap.row("jvav_types", it->second, scalar ? context.declarations.scalars.at(*scalar).name : type_name(type));
                }
                trap.row("jvav_type_of", entity, it->second);
            }

            // Imported functions have signatures even when their implementation
            // is embedded in Mamba and has no file in the source archive.
            label symbol_label(symbol_id id) {
                auto [it, inserted] = symbols.try_emplace({id.file_index, id.index});
                if (!inserted) return it->second;
                const auto entity = it->second = trap.fresh();
                const auto& item = context[id];
                const auto* function = std::get_if<function_symbol>(&item.value);
                const auto* parameter = std::get_if<parameter_symbol>(&item.value);
                const auto kind = function ? "function" : parameter ? "parameter" : "variable";
                trap.row("jvav_symbols", entity, kind, item.name, context.module(id.file_index));
                if (function) {
                    emit_type(entity, function->return_type, item.scalar);
                    for (std::size_t i = 0; i < function->parameters.size(); ++i)
                        trap.row("jvav_parameters", entity, i, symbol_label(function->parameters[i]));
                } else if (parameter) {
                    emit_type(entity, parameter->type, item.scalar);
                } else if (const auto type = std::get<variable_symbol>(item.value).type) {
                    emit_type(entity, *type, item.scalar);
                }
                return entity;
            }

            void emit_location(label entity, label file, const lexical_result& lexical, const codeql_source& source, source_span span) {
                // Transition lowering rewrites lengths without a source map.
                if (source.expanded || !span.length || span.offset >= source.original.size() ||
                    span.length > source.original.size() - span.offset) return;
                auto position = [&](std::size_t offset) {
                    const auto& starts = lexical.line_starts;
                    const auto next = std::upper_bound(starts.begin(), starts.end(), offset);
                    return std::pair{static_cast<std::size_t>(next - starts.begin()), offset - *(next - 1) + 1};
                };
                const auto [line, column] = position(span.offset);
                const auto [last_line, last_column] = position(span.offset + span.length - 1);
                const auto location = trap.fresh();
                trap.row("locations_default", location, file, line, column, last_line, last_column);
                trap.row("jvav_locations", entity, location);
            }

            void emit_binding(label entity, const compilation_unit_result& file, node_id id) {
                if (const auto* bound = file.expression_for(id)) emit_type(entity, bound->type, bound->scalar);
                const auto binding = file.binding_for(id);
                if (binding) trap.row("jvav_bindings", entity, symbol_label(*binding));
                if (const auto it = file.function_addresses.find(id.index); it != file.function_addresses.end())
                    trap.row("jvav_addresses", entity, symbol_label(it->second));
                if (const auto it = file.constant_references.find(id.index); it != file.constant_references.end())
                    trap.row("jvav_constants", entity, symbol_label(it->second));

                if (!std::holds_alternative<call_expression>(file.syntax.tree[id].value)) return;
                if (file.indirect_calls.contains(id.index)) {
                    trap.row("jvav_indirect_calls", entity);
                } else if (binding && std::holds_alternative<function_symbol>(context[*binding].value)) {
                    trap.row("jvav_call_targets", entity, symbol_label(*binding));
                }
            }

            void emit_syntax(label entity, const syntax_node& node, std::string_view text, const std::vector<label>& nodes) {
                std::size_t index = 0;
                auto child = [&](node_id id) { trap.row("jvav_children", entity, index++, nodes.at(id.index)); };
                const auto& value = node.value;
                if (const auto* unit = std::get_if<compilation_unit>(&value)) {
                    for (const auto member : unit->members) child(member);
                } else if (const auto* record = std::get_if<native_type_declaration>(&value)) {
                    if (record->fields) {
                        for (const auto& field : *record->fields)
                            if (field.initializer) child(*field.initializer);
                    }
                } else {
                    detail::visit_children(value, child);
                }

                if (const auto* directive = std::get_if<namespace_directive>(&value); directive && directive->is_import) {
                    // Header imports share a language marker even for distinct headers.
                    const auto name = path_name(directive->name.text(text));
                    if (name != "C" && name != "cpp" && name != "objc")
                        trap.row("jvav_namespace_imports", entity, name);
                }
                if (const auto* call = std::get_if<call_expression>(&value)) {
                    for (std::size_t step = 0; step < call->arguments.size(); ++step) {
                        const auto slot = call->parameter_at(step);
                        trap.row("jvav_arguments", entity, slot, step, nodes.at(call->arguments.at(slot).index), call->uses_default(slot));
                    }
                }
                if (node.unsafe_context) trap.row("jvav_unsafe", entity);
                std::visit([&]<class T>(const T& syntax) {
                    if constexpr (requires { syntax.name.text(text); }) {
                        if (syntax.name.length) trap.row("jvav_names", entity, syntax.name.text(text));
                    } else if constexpr (std::is_same_v<T, name_expression> || std::is_same_v<T, qualified_name_expression>) {
                        trap.row("jvav_names", entity, node.span.text(text));
                    } else if constexpr (std::is_same_v<T, literal_expression>) {
                        if (syntax.written) trap.row("jvav_literals", entity, node.span.text(text));
                    } else if constexpr (std::is_same_v<T, binary_expression>) {
                        trap.row("jvav_operators", entity, syntax.operator_text(text));
                    } else if constexpr (std::is_same_v<T, unary_expression> || std::is_same_v<T, assignment_expression>) {
                        if (syntax.operator_span.length) trap.row("jvav_operators", entity, syntax.operator_span.text(text));
                    }
                }, value);
            }

        public:
            extractor(std::ostream& stream, const compilation_context& context) : trap(stream), context(context) {}

            void emit_file(std::size_t index, const codeql_source& source, std::string_view path) {
                const auto file_id = trap.fresh();
                trap.row("files", file_id, path);
                if (source.expanded) trap.row("jvav_expanded", file_id);
                const auto& file = context.files.at(index);
                const auto& tree = file.syntax.tree;
                const auto nodes = trap.labels(tree.nodes.size() + tree.pending_defaults.size());
                for (std::size_t i = 0; i < nodes.size(); ++i) {
                    const node_id id{i};
                    const auto& node = tree[id];
                    trap.row("jvav_nodes", nodes[i], file_id, node_kind(node.value));
                    if (i > tree.root.index) trap.row("jvav_generated", nodes[i]);
                    emit_location(nodes[i], file_id, file.syntax.lexical, source, node.span);
                    emit_syntax(nodes[i], node, source.analyzed, nodes);
                    emit_binding(nodes[i], file, id);
                    if (const auto* graph = file.flow_for(id)) emit_flow(trap, *graph, nodes[i], nodes);
                }
                for (std::size_t i = 0; i < file.symbols.size(); ++i) {
                    const auto entity = symbol_label({index, i});
                    const auto& item = file.symbols[i];
                    emit_location(entity, file_id, file.syntax.lexical, source, item.name_span);
                    if (const auto* fn = std::get_if<function_symbol>(&item.value))
                        trap.row("jvav_declarations", entity, nodes.at(fn->declaration.index));
                    if (const auto* var = std::get_if<variable_symbol>(&item.value))
                        trap.row("jvav_declarations", entity, nodes.at(var->declaration.index));
                }
            }
        };

        std::string normalized_path(const fs::path& path) {
            const auto bytes = fs::canonical(path).generic_u8string();
            std::string result(bytes.begin(), bytes.end());
#ifdef _WIN32
            if (result.starts_with("//?/UNC/")) result.replace(0, 8, "//");
            else if (result.starts_with("//?/")) result.erase(0, 4);
#endif
            return result;
        }

        fs::path archive_path(std::string path) {
#ifdef _WIN32
            if (path.starts_with("//")) path.replace(0, 2, "unc/");
            else if (path.size() >= 2 && path[1] == ':') path[1] = '_';
            else throw std::invalid_argument(path);
#else
            path.erase(0, 1);
#endif
            return fs::path(std::u8string(path.begin(), path.end()));
        }

        // A failed close must not leave a partial file for the CLI to import.
        void publish(const fs::path& destination, const std::string& suffix, auto write) try {
            fs::create_directories(destination.parent_path());
            auto temporary = destination;
            temporary += ".tmp." + suffix;
            std::ofstream stream;
            stream.exceptions(std::ios::badbit | std::ios::failbit);
            stream.open(temporary, std::ios::binary);
            try {
                write(stream);
                stream.close();
                fs::rename(temporary, destination);
            } catch (...) {
                stream.exceptions(std::ios::goodbit);
                if (stream.is_open()) stream.close();
                std::error_code ignored;
                fs::remove(temporary, ignored);
                throw;
            }
        } catch (const std::ios_base::failure& error) {
            throw fs::filesystem_error(error.what(), destination, error.code());
        }
    }

    codeql_output::codeql_output(const fs::path& directory, const language_pack& language) {
        if (directory.empty()) {
            const auto* trap = std::getenv("CODEQL_EXTRACTOR_JVAV_TRAP_DIR");
            const auto* archive = std::getenv("CODEQL_EXTRACTOR_JVAV_SOURCE_ARCHIVE_DIR");
            if (!trap || !*trap || !archive || !*archive) throw std::invalid_argument(language(msg::codeql_output));
            trap_directory = trap;
            archive_directory = archive;
        } else {
            if (directory == "-") throw std::invalid_argument(language(msg::codeql_output));
            trap_directory = directory / "trap";
            archive_directory = directory / "src";
        }
    }

    void codeql_output::emit(const compilation_context& context, std::span<const codeql_source> sources) const {
        std::random_device random;
        const auto suffix = std::to_string(random()) + "-" + std::to_string(random());
        const auto output = trap_directory / ("mamba-" + suffix + ".trap");
        publish(output, suffix, [&](std::ostream& stream) {
            extractor database(stream, context);
            for (std::size_t i = 0; i < sources.size(); ++i) {
                const auto& source = sources[i];
                const auto path = normalized_path(source.path);
                publish(archive_directory / archive_path(path), suffix, [&](std::ostream& file) {
                    file << source.original;
                });
                database.emit_file(i, source, path);
            }
        });
    }
}
