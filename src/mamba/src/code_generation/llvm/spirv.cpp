#include <code_generation/spirv.h>
#include <code_analysis/binding/operations.h>
#include <code_generation/source_error.h>
#include <messages.h>

#include <llvm/ADT/SmallString.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Program.h>

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <system_error>

namespace mamba {
    namespace {
        // Only generated identifiers, typed constants and known operators enter
        // GLSL. Jvav name resolution and type conversion have already run.
        std::string local_name(symbol_id id) {
            return "v" + std::to_string(id.index);
        }

        std::string function_name(symbol_id id) {
            return "f" + std::to_string(id.file_index) + "_" + std::to_string(id.index);
        }

        struct shader {
            const compilation_context& context;
            const language_pack& language;
            std::string_view stage;
            bool single_precision;
            bool writes_position = false;
            std::set<int> inputs, outputs, textures, buffers;
            std::set<std::string> pending, emitted;
            std::string definitions;

            std::string generate(symbol_id entry);
            std::string function(symbol_id id);
        };

        struct function_writer {
            shader& module;
            const compilation_unit_result& file;
            std::size_t index;
            std::set<std::size_t> locals;
            bool can_write;

            [[noreturn]] void fail(node_id node) const {
                throw source_error(index, file.syntax.tree[node].span, module.language(msg::shader_unsupported));
            }

            std::string type(type_symbol value, node_id node) const {
                if (value == type_symbol::integer) return "int";
                if (value == integer_type(32, true)) return "uint";
                if (value == type_symbol::boolean) return "bool";
                if (value == type_symbol::single) return "float";
                if (value == type_symbol::real) return module.single_precision ? "float" : "double";
                if (value == type_symbol::void_type) return "void";
                fail(node);
            }

            std::string constant(node_id node, const constant_value& value) const {
                if (auto* b = std::get_if<bool>(&value)) return *b ? "true" : "false";
                if (auto* i = std::get_if<std::int32_t>(&value)) {
                    if (*i == std::numeric_limits<std::int32_t>::min()) return "(-2147483647 - 1)";
                    return "(" + std::to_string(*i) + ")";
                }
                if (auto* u = std::get_if<sized_integer>(&value); u && u->type == integer_type(32, true))
                    return u->decimal + "u";
                auto floating = [&](auto number, bool single) {
                    if (!std::isfinite(number)) fail(node);
                    char digits[64];
                    auto end = std::to_chars(digits, digits + sizeof digits, number, std::chars_format::scientific);
                    if (end.ec != std::errc{}) fail(node);
                    return "(" + std::string(digits, end.ptr) + (single ? "f)" : "lf)");
                };
                if (auto* f = std::get_if<float>(&value)) return floating(*f, true);
                if (auto* d = std::get_if<double>(&value)) return floating(*d, module.single_precision);
                fail(node);
            }

            int slot(node_id node, int maximum = std::numeric_limits<int>::max()) const {
                const auto* bound = file.expression_for(node);
                const auto* value = bound ? std::get_if<std::int32_t>(&bound->constant) : nullptr;
                if (!value || *value < 0 || *value > maximum)
                    throw source_error(index, file.syntax.tree[node].span, module.language(msg::shader_index));
                return *value;
            }

            std::string builtin(node_id node, const call_expression& call, std::string_view name) {
                const auto& args = call.arguments;
                const auto stage = module.stage;
                auto arg = [&](std::size_t i) { return expression(args.at(i)); };
                auto component = [&](std::size_t i, int limit = 3) {
                    return "[" + std::to_string(slot(args.at(i), limit)) + "]";
                };
                auto resource = [&](std::set<int>& declarations) {
                    const auto number = slot(args.front());
                    declarations.insert(number);
                    return std::to_string(number);
                };
                auto real = [&](const std::string& value) {
                    return module.single_precision ? value : "double(" + value + ")";
                };
                auto vector = [&](std::size_t i) {
                    return "vec4(" + arg(i) + "," + arg(i + 1) + "," + arg(i + 2) + "," + arg(i + 3) + ")";
                };
                if (stage == "vertex") {
                    if (name == "vertex_index" && args.empty()) return "gl_VertexIndex";
                    if (name == "instance_index" && args.empty()) return "gl_InstanceIndex";
                    if (name == "vertex_position" && args.size() == 4 && can_write) {
                        module.writes_position = true;
                        return "gl_Position = " + vector(0);
                    }
                }
                if (stage == "fragment") {
                    if (name == "frag_coord" && args.size() == 1) return real("gl_FragCoord" + component(0));
                    if (name == "sample_2d" && args.size() == 4) {
                        const auto binding = resource(module.textures);
                        return real("texture(tex" + binding + ",vec2(" + arg(1) + "," + arg(2) + "))" + component(3));
                    }
                }
                if (stage != "compute") {
                    if (name == "shader_input" && args.size() == 2) {
                        const auto location = resource(module.inputs);
                        return real("in" + location + component(1));
                    }
                    if (name == "shader_output" && args.size() == 5 && can_write) {
                        const auto location = resource(module.outputs);
                        return "out" + location + " = " + vector(1);
                    }
                } else {
                    if (name == "global_id" && args.size() == 1) return "gl_GlobalInvocationID" + component(0, 2);
                    if ((name == "buffer_read" && args.size() == 2) ||
                        (name == "buffer_write" && args.size() == 3 && can_write)) {
                        const auto binding = resource(module.buffers);
                        auto address = "buf" + binding + ".data[" + arg(1) + "]";
                        return args.size() == 2 ? address : address + " = " + arg(2);
                    }
                }
                throw source_error(index, file.syntax.tree[node].span, module.language(msg::shader_builtin, name, stage));
            }

            std::string operation(token_kind op, node_id node) const {
                using enum token_kind;
                switch (op) {
                    case plus: return "+";
                    case minus: return "-";
                    case star: return "*";
                    case slash: return "/";
                    case percent: return "%";
                    case shift_left: return "<<";
                    case shift_right: return ">>";
                    case ampersand: return "&";
                    case token_kind::pipe: return "|";
                    case hat: return "^";
                    case bang: return "!";
                    case tilde: return "~";
                    case double_ampersand: return "&&";
                    case double_pipe: return "||";
                    case double_equals: return "==";
                    case bang_equals: return "!=";
                    case less: return "<";
                    case less_equals: return "<=";
                    case greater: return ">";
                    case greater_equals: return ">=";
                    default: fail(node);
                }
            }

            std::string local(node_id node) const {
                const auto id = file.symbol_for(node);
                if (!id || id->file_index != index || !locals.contains(id->index)) fail(node);
                return local_name(*id);
            }

            std::string expression(node_id node, bool statement = false) {
                const auto* bound = file.expression_for(node);
                if (!bound) fail(node);
                const auto result = type(bound->converted_type(), node);
                if (!std::holds_alternative<std::monostate>(bound->constant))
                    return constant(node, bound->converted_constant());
                auto value = evaluate(node, *bound, statement);
                if (bound->type != bound->converted_type()) return result + "(" + value + ")";
                return value;
            }

            std::string evaluate(node_id node, const bound_expression& bound, bool statement) {
                const auto& syntax = file.syntax.tree[node].value;
                if (std::holds_alternative<name_expression>(syntax)) return local(node);
                if (const auto* group = std::get_if<parenthesized_expression>(&syntax))
                    return expression(group->expression, statement);
                if (const auto* unary = std::get_if<unary_expression>(&syntax)) {
                    if (unary->operation == token_kind::open_parenthesis) {
                        // GLSL's out-of-range float-to-int cast does not saturate.
                        if (is_floating(bound.operation->operand_type) && is_integer(bound.type)) fail(node);
                        return type(bound.type, node) + "(" + expression(unary->operand) + ")";
                    }
                    if (unary->operation != token_kind::plus && unary->operation != token_kind::minus &&
                        unary->operation != token_kind::tilde && unary->operation != token_kind::bang) fail(node);
                    return "(" + operation(unary->operation, node) + " " + expression(unary->operand) + ")";
                }
                if (const auto* binary = std::get_if<binary_expression>(&syntax)) {
                    auto left = expression(binary->left);
                    auto right = expression(binary->right);
                    if (binary->operation == token_kind::shift_left || binary->operation == token_kind::shift_right)
                        right = "(uint(" + right + ") & 31u)";
                    return "(" + left + " " + operation(binary->operation, node) + " " + right + ")";
                }
                if (const auto* assign = std::get_if<assignment_expression>(&syntax); assign && statement) {
                    const auto target = local(assign->target);
                    auto value = expression(assign->value);
                    if (bound.operation) {
                        const auto op = bound.operation->operation;
                        if (op == token_kind::shift_left || op == token_kind::shift_right)
                            value = "(uint(" + value + ") & 31u)";
                        value = target + " " + operation(op, node) + " " + value;
                    }
                    return target + " = " + value;
                }
                if (const auto* call = std::get_if<call_expression>(&syntax)) {
                    const auto id = file.symbol_for(node);
                    if (!id || !call->evaluation_order.empty() ||
                        !std::holds_alternative<function_symbol>(module.context[*id].value)) fail(node);
                    if (bound.type == type_symbol::void_type && (!statement || !can_write)) fail(node);
                    if (module.context.function_syntax(*id).external()) {
                        const auto instruction = detail::operation(module.context, *id, "shader_operation");
                        if (instruction.empty()) fail(node);
                        return builtin(node, *call, instruction);
                    }
                    auto text = module.function(*id) + "(";
                    for (std::size_t i = 0; i < call->arguments.size(); ++i) {
                        if (i) text += ",";
                        text += expression(call->arguments[i]);
                    }
                    return text + ")";
                }
                fail(node);
            }

            std::string statement(node_id node) {
                const auto& syntax = file.syntax.tree[node].value;
                if (const auto* block = std::get_if<block_statement>(&syntax)) {
                    std::string text = "{\n";
                    for (auto child : block->statements) text += statement(child);
                    return text + "}\n";
                }
                if (const auto* variable = std::get_if<variable_declaration>(&syntax)) {
                    const auto id = file.symbol_for(node);
                    if (!id) fail(node);
                    const auto& symbol = std::get<variable_symbol>(module.context[*id].value);
                    if (!symbol.type) fail(node);
                    locals.insert(id->index);
                    return type(*symbol.type, node) + " " + local_name(*id) + " = " + expression(variable->initializer) + ";\n";
                }
                if (const auto* op = std::get_if<expression_statement>(&syntax))
                    return expression(op->expression, true) + ";\n";
                if (const auto* branch = std::get_if<if_statement>(&syntax)) {
                    if (branch->constant_begin) fail(node);
                    auto text = "if (" + expression(branch->condition) + ") {\n" + statement(branch->then_branch) + "}\n";
                    if (branch->else_branch) text += "else {\n" + statement(*branch->else_branch) + "}\n";
                    return text;
                }
                if (const auto* loop = std::get_if<while_statement>(&syntax))
                    return "while (" + expression(loop->condition) + ") {\n" + statement(loop->body) + "}\n";
                if (const auto* loop = std::get_if<do_while_statement>(&syntax))
                    return "do {\n" + statement(loop->body) + "} while (" + expression(loop->condition) + ");\n";
                if (const auto* loop = std::get_if<for_statement>(&syntax)) {
                    const auto* range = std::get_if<range_initializer>(&file.syntax.tree[loop->initializer].value);
                    std::string text = "{\n";
                    if (range) {
                        text += statement(range->counter);
                        text += statement(range->limit);
                    } else text += statement(loop->initializer);
                    const auto condition = expression(loop->condition);
                    const auto update = expression(loop->update, true);
                    if (loop->last_iteration) {
                        // A continue also passes through the update expression.
                        const auto& step = std::get<assignment_expression>(file.syntax.tree[loop->update].value);
                        text += "for (bool more = " + condition + "; more; more = !" + expression(*loop->last_iteration);
                        text += ", more ? (" + update + ") : " + local(step.target) + ") {\n";
                    } else text += "for (;" + condition + ";" + update + ") {\n";
                    return text + statement(loop->body) + "}\n}\n";
                }
                if (std::holds_alternative<break_statement>(syntax)) return "break;\n";
                if (std::holds_alternative<continue_statement>(syntax)) return "continue;\n";
                if (const auto* exit = std::get_if<return_statement>(&syntax))
                    return exit->expression ? "return " + expression(*exit->expression) + ";\n" : "return;\n";
                fail(node);
            }
        };

        // Generate only the entry's call graph, with dependencies before callers.
        std::string shader::function(symbol_id id) {
            const auto name = function_name(id);
            if (emitted.contains(name)) return name;
            const auto& symbol = context[id];
            const auto& signature = std::get<function_symbol>(symbol.value);
            const auto& decl = context.function_syntax(id);
            if (!pending.insert(name).second)
                throw source_error(id.file_index, symbol.name_span, language(msg::shader_recursive, symbol.name));
            function_writer writer{ *this, context.files[id.file_index], id.file_index, {},
                                    signature.return_type == type_symbol::void_type };
            if (!decl.body() || decl.external() || decl.has_constant_parameters() || !decl.patterns.empty() ||
                !signature.is_noexcept() || signature.variadic || decl.evaluation == evaluation_policy::immediate)
                writer.fail(signature.declaration);

            auto header = writer.type(signature.return_type, signature.declaration) + " " + name + "(";
            for (auto param : signature.parameters) {
                const auto& p = std::get<parameter_symbol>(context[param].value);
                if (p.borrow != borrow_kind::none) writer.fail(signature.declaration);
                if (!writer.locals.empty()) header += ",";
                header += writer.type(p.type, signature.declaration) + " " + local_name(param);
                writer.locals.insert(param.index);
            }
            auto body = writer.statement(*decl.body());
            definitions += header + ") " + body;
            pending.erase(name);
            emitted.insert(name);
            return name;
        }

        std::string shader::generate(symbol_id entry) {
            const auto main = function(entry);
            if (stage == "vertex" && !writes_position)
                throw source_error(entry.file_index, context[entry].name_span, language(msg::shader_position));
            std::string text = "#version 450\n";
            if (stage == "compute") text += "layout(local_size_x=1,local_size_y=1,local_size_z=1) in;\n";
            for (auto n : inputs) {
                const auto id = std::to_string(n);
                text += "layout(location=" + id + ") in vec4 in" + id + ";\n";
            }
            for (auto n : outputs) {
                const auto id = std::to_string(n);
                text += "layout(location=" + id + ") out vec4 out" + id + ";\n";
            }
            for (auto n : textures) {
                const auto id = std::to_string(n);
                text += "layout(set=0,binding=" + id + ") uniform sampler2D tex" + id + ";\n";
            }
            for (auto n : buffers) {
                const auto id = std::to_string(n);
                text += "layout(std430,set=0,binding=" + id + ") buffer Block" + id + " { uint data[]; } buf" + id + ";\n";
            }
            return text + definitions + "void main() { " + main + "(); }\n";
        }

        struct shader_directory {
            std::filesystem::path path;

            shader_directory() {
                llvm::SmallString<256> name;
                if (auto error = llvm::sys::fs::createUniqueDirectory("mamba-spirv", name))
                    throw std::system_error(error);
                path = name.str().str();
            }

            ~shader_directory() {
                std::error_code ignored;
                std::filesystem::remove_all(path, ignored);
            }
        };

        std::string glslc(const language_pack& language) {
            if (const auto* path = std::getenv("MAMBA_GLSLC"); path && *path) return path;
            if (auto path = llvm::sys::findProgramByName("glslc")) return *path;
            throw std::runtime_error(language(msg::shader_tool));
        }

        std::string compile_shader(const std::string& source, std::string_view stage,
                                   llvm_optimization optimization, const language_pack& language) {
            const auto compiler = glslc(language);
            const shader_directory work;
            const auto input = (work.path / "shader.glsl").string();
            const auto output = (work.path / "shader.spv").string();
            std::ofstream file(input, std::ios::binary);
            file << source;
            file.close();
            if (!file) throw std::runtime_error(language(msg::write_failed, input));

            const auto option = "-fshader-stage=" + std::string(stage);
            std::vector<llvm::StringRef> args{ compiler, "--target-env=vulkan1.0", option };
            switch (optimization) {
                case llvm_optimization::unspecified: break;
                case llvm_optimization::O0: args.push_back("-O0"); break;
                case llvm_optimization::Os:
                case llvm_optimization::Oz: args.push_back("-Os"); break;
                default: args.push_back("-O"); break;
            }
            args.insert(args.end(), { input, "-o", output });
            if (llvm::sys::ExecuteAndWait(compiler, args) != 0)
                throw std::runtime_error(language(msg::shader_failed));
            auto image = llvm::MemoryBuffer::getFile(output, false);
            if (!image) throw std::system_error(image.getError());
            const auto bytes = (*image)->getBuffer();
            if (bytes.size() < 20 || bytes.size() % 4 || bytes.take_front(4) != "\x03\x02\x23\x07")
                throw std::runtime_error(language(msg::shader_failed));
            return bytes.str();
        }
    }

    std::string emit_spirv(const compilation_context& context, std::string_view stage, std::string_view entry,
                           bool single_precision, llvm_optimization optimization) {
        const auto language = context.files.empty() ? language_pack{} : context.files.front().syntax.language;
        if (stage != "vertex" && stage != "fragment" && stage != "compute")
            throw std::invalid_argument(language(msg::shader_stage));
        const auto id = context.find_function(entry);
        if (!id || !context.function_syntax(*id).body() || context.function_syntax(*id).external())
            throw std::invalid_argument(language(msg::shader_entry, entry));
        const auto& signature = std::get<function_symbol>(context[*id].value);
        if (!signature.parameters.empty() || signature.return_type != type_symbol::void_type)
            throw source_error(id->file_index, context[*id].name_span, language(msg::shader_entry, entry));
        for (std::size_t i = 0; i < context.files.size(); ++i) {
            const auto& file = context.files[i];
            const auto& tree = file.syntax.tree;
            if (file.flow_for(tree.root))
                throw source_error(i, tree[tree.root].span, language(msg::shader_initializer));
        }
        shader module{ context, language, stage, single_precision };
        return compile_shader(module.generate(*id), stage, optimization, language);
    }
} // namespace mamba
