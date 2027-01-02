#include <code_generation/process_entry.h>
#include <code_analysis/binding/exceptions.h>
#include <code_analysis/binding/operations.h>

#include <hosted.h>
#include <algorithm>
#include <map>
#include <stdexcept>

namespace mamba {
    namespace {
        using std::string;
        using std::string_view;
        using std::to_string;
        using kind = token_kind;

        string local(symbol_id id) { return "s" + to_string(id.index); }
        string block_name(block_id id) { return "b" + to_string(id.index); }

        // The bootstrap runtime has a word-sized ABI. Only the embedded
        // library uses these adapters. Program definitions are lowered normally.
        namespace hosted_abi {
            string_view storage(const compilation_context& context, type_symbol type) {
                if (is_enum_type(type)) return detail::enum_operation(context, context.declarations.definition(type), "bootstrap_layout");
                if (!is_native_type(type)) return {};
                return detail::model(context, context.declarations.native_definition(type), "bootstrap_layout");
            }

            string_view resolve(const compilation_context& context, symbol_id id) {
                const auto role = detail::operation(context, id, "bootstrap_operation");
                if (!role.empty()) return role;
                const auto& fn = context.function_syntax(id);
                if (fn.constructor == constructor_kind::none) return {};
                const auto result = std::get<function_symbol>(context[id].value).return_type;
                if (!is_native_type(result)) return {};
                return detail::model(context, context.declarations.native_definition(result), "bootstrap_operation");
            }
        }

        // Only reachable functions need bodies. Standard library operations at
        // the hosted ABI boundary are implemented by the Darwin runtime.
        struct hosted_module {
            const compilation_context& context;
            std::span<const string_view> sources;
            std::vector<symbol_id> pending;
            std::map<string, string> strings;
            string globals, code;
            bool has_host_errors = false;

            // Only the Darwin runtime uses fixed ordinals. Translate on entry
            // so user code, rethrows and queries all see compilation-local codes.
            void emit_host_status() {
                if (!has_host_errors) return;
                constexpr auto& names = jvav::word::statuses;
                code += "local .host_status status\n";
                for_each_exception(context, [&](exception_value value) {
                    if (!is_enum_type(value.type)) return;
                    const auto& type = context.declarations.definition(value.type);
                    const auto domain = detail::enum_operation(context, type, "bootstrap_status");
                    if (domain.empty()) return;
                    const auto& member = type.members.at(value.ordinal);
                    auto it = std::ranges::find_if(names, [&](const auto& status) {
                        return status.domain == domain && status.member == member;
                    });
                    if (it == std::end(names)) return;
                    auto id = to_string(it - names + 1);
                    code += "eq match status " + id + "\nzero match next" + id + "\nreturn " +
                        to_string(exception_code(context, value)) + "\nlabel next" + id + "\n";
                });
                code += "trap\nend\n";
            }

            string function(symbol_id id) {
                if (!std::ranges::contains(pending, id)) pending.push_back(id);
                return ".fn." + to_string(id.file_index) + "." + to_string(id.index);
            }

            string literal(const string& bytes) {
                auto [it, added] = strings.try_emplace(bytes);
                if (added) {
                    it->second = ".str." + to_string(strings.size());
                    globals += "text " + it->second + " ";
                    constexpr auto hex = "0123456789ABCDEF";
                    for (unsigned char c : bytes) {
                        globals += hex[c >> 4];
                        globals += hex[c & 15];
                    }
                    globals += '\n';
                }
                return "@" + it->second;
            }
        };

        class hosted_function {
            hosted_module& module;
            const compilation_context& context;
            function_body file;
            string_view source;
            const function_symbol& fn;
            const basic_block* block = nullptr;
            std::size_t serial = 0;
            std::vector<string> inputs;

            const syntax_value& syntax(node_id n) const { return file.syntax.tree[n].value; }
            const bound_expression& bound(node_id n) const {
                auto* result = file.expression_for(n);
                if (!result) unsupported(n);
                return *result;
            }
            [[noreturn]] void unsupported(node_id n) const {
                throw std::invalid_argument("unsupported hosted operation " + to_string(syntax(n).index()) + " in " +
                    string(file.syntax.tree[fn.declaration].span.text(source).substr(0, 42)) + ": " +
                    string(file.syntax.tree[n].span.text(source).substr(0, 90)));
            }
        public:
            void line(const string& s) { module.code += s + "\n"; }
            string label() { return "L" + to_string(++serial); }
            string op(const string& code, const string& args) {
                auto dest = "v" + to_string(++serial);
                line(code + " " + dest + " " + args);
                return dest;
            }
            string runtime(const string& name, const string& args = {}) {
                return op("call", ".rt." + name + " " + args);
            }

        private:
            string error(node_id n) {
                const auto type = bound(n).type;
                auto value = expression(n);
                if (type == type_symbol::exception_type) return value;
                return op("add", value + " " + to_string(context.declarations.definition(type).first_exception));
            }

            string matches(const string& code, exception_range range) {
                if (range.first == range.last) return op("eq", code + " " + to_string(range.first));
                auto offset = op("sub", code + " " + to_string(range.first));
                return op("ule", offset + " " + to_string(range.last - range.first));
            }

            string describe(const string& code, exception_property property) {
                if (property == exception_property::code) return "0";
                auto result = op("move", "0");
                auto done = label();
                for_each_exception(context, [&](exception_value value) {
                    auto next = label();
                    auto equal = op("eq", code + " " + to_string(exception_code(context, value)));
                    line("zero " + equal + " " + next);
                    line("move " + result + " " + module.literal(exception_text(context, value, property)));
                    line("jump " + done);
                    line("label " + next);
                });
                line("label " + done);
                return result;
            }

            void propagate(const string& code) {
                for (const auto& handler : block->handlers) {
                    const bool all = catches_all(file.source, handler.pattern);
                    auto next = label();
                    if (!all) {
                        auto match = matches(code, exception_pattern(context, file.source, handler.pattern));
                        line("zero " + match + " " + next);
                    }
                    if (handler.saved || (handler.pattern && std::holds_alternative<caught_value>(syntax(*handler.pattern))))
                        line("move caught " + code);
                    line("store @.error 0");
                    line("jump " + block_name(handler.target));
                    if (all) return;
                    line("label " + next);
                }
                line("return 0");
            }

            string checked(const string& result, bool host = false) {
                auto code = op("load", "@.error");
                auto failed = op("ne", code + " 0");
                auto resume = label();
                line("zero " + failed + " " + resume);
                if (host) {
                    module.has_host_errors = true;
                    code = op("call", ".host_status " + code);
                    line("store @.error " + code);
                }
                propagate(code);
                line("label " + resume);
                return result;
            }

            string constant(node_id n) {
                const auto& value = bound(n).constant;
                if (auto p = std::get_if<constant_string>(&value)) return module.literal(**p);
                if (auto p = std::get_if<std::int32_t>(&value)) return to_string(*p);
                if (auto p = std::get_if<sized_integer>(&value)) return to_string(p->low_bits());
                if (auto p = std::get_if<bool>(&value)) return *p ? "1" : "0";
                if (auto p = std::get_if<constant_array>(&value); p && (*p)->elements.empty()) return "0";
                unsupported(n);
            }

            string arithmetic(kind k, type_symbol t, string a, string b) {
                if (is_optional(t)) {
                    const auto done = label();
                    const auto left = op("ne", a + " 0");
                    const auto right = op("ne", b + " 0");
                    const auto result = op(k == kind::double_equals ? "eq" : "ne", left + " " + right);
                    line("zero " + left + " " + done);
                    line("zero " + right + " " + done);
                    const auto value = arithmetic(k, element_type(t), op("load", a), op("load", b));
                    line("move " + result + " " + value);
                    line("label " + done);
                    return result;
                }
                if (is_text(t)) {
                    if (k == kind::plus) return runtime("concat", a + " " + b);
                    auto same = runtime("eq", a + " " + b);
                    return k == kind::double_equals ? same : op("xor", same + " 1");
                }
                const bool sign = is_integer(t) && !is_unsigned_integer(t);
                const auto bits = integer_width(t);
                const string width = bits == 32 ? " 32" : bits == 8 ? " 8" : " 64";
                string code;
                switch (k) {
                case kind::plus: code = "add"; break;
                case kind::minus: code = "sub"; break;
                case kind::star: code = "mul"; break;
                case kind::ampersand: code = "and"; break;
                case kind::pipe: code = "or"; break;
                case kind::hat: code = "xor"; break;
                case kind::shift_left: code = "shl"; break;
                case kind::shift_right: code = sign ? "ashr" : "lshr"; break;
                case kind::double_equals: code = "eq"; break;
                case kind::bang_equals: code = "ne"; break;
                case kind::less: code = sign ? "slt" : "ult"; break;
                case kind::greater: code = sign ? "sgt" : "ugt"; break;
                case kind::less_equals: code = sign ? "sle" : "ule"; break;
                case kind::greater_equals: code = sign ? "sge" : "uge"; break;
                case kind::slash: case kind::percent: {
                    auto valid = label();
                    line("zero " + op("eq", b + " 0" + width) + " " + valid);
                    line("trap");
                    line("label " + valid);
                    code = sign ? "s" : "u";
                    code += k == kind::slash ? "div" : "rem";
                    break;
                }
                default: throw std::invalid_argument("unsupported hosted arithmetic " + to_string(unsigned(k)));
                }
                return op(code, a + " " + b + width);
            }

            string binary(node_id n, const binary_expression& b) {
                const auto& operation = bound(n).operation.value();
                auto k = operation.operation;
                if (operation.operand_type == type_symbol::exception_type && (k == kind::double_equals || k == kind::bang_equals)) {
                    auto left = error(b.left);
                    return arithmetic(k, type_symbol::integer, left, error(b.right));
                }
                auto left = expression(b.left);
                if (operation.presence_test) return arithmetic(k, type_symbol::integer, left, expression(b.right));
                if (operation.variant_test)
                    return op("eq", op("load", left) + " " + to_string(operation.field_index));
                if (k == kind::coalesce && bound(n).type == type_symbol::void_type) {
                    auto end = label();
                    line("zero " + op("eq", left + " 0") + " " + end);
                    expression(b.right);
                    line("label " + end);
                    return "0";
                }
                if (k == kind::double_pipe || k == kind::double_ampersand || k == kind::coalesce) {
                    auto result = op("move", left);
                    auto end = label();
                    if (k == kind::coalesce) {
                        auto fallback = label();
                        line("zero " + op("ne", left + " 0") + " " + fallback);
                        if (is_optional(operation.operand_type) && bound(n).type != operation.operand_type)
                            line("load " + result + " " + left);
                        line("jump " + end);
                        line("label " + fallback);
                    } else {
                        if (k == kind::double_pipe) left = op("xor", left + " 1");
                        line("zero " + left + " " + end);
                    }
                    line("move " + result + " " + expression(b.right));
                    line("label " + end);
                    return result;
                }
                return arithmetic(k, operation.operand_type, left, expression(b.right));
            }

            string select(node_id n, const match_statement& match) {
                auto result = op("move", "0");
                auto end = label();
                if (match.subject) statement(*match.subject);
                for (const auto& arm : match.arms) {
                    if (arm.guard || !arm.bindings.empty()) unsupported(n);
                    auto yes = label(), next = label();
                    for (auto test : arm.tests) {
                        auto cond = expression(test);
                        line("zero " + op("eq", cond + " 0") + " " + yes);
                    }
                    line("jump " + next);
                    line("label " + yes);
                    line("move " + result + " " + expression(arm.body));
                    line("jump " + end);
                    line("label " + next);
                }
                if (match.fallback) line("move " + result + " " + expression(*match.fallback));
                else line("trap");
                line("label " + end);
                return result;
            }

            string library_call(node_id n, string_view adapter, const std::vector<string>& args, const string& operands) {
                if (adapter.empty()) unsupported(n);
                const auto split = adapter.find(' ');
                const auto operation = adapter.substr(0, split);
                const string operand(split == string_view::npos ? string_view{} : adapter.substr(split + 1));
                if (operation == "constant") return operand;
                if (operation == "identity") return args.at(0);
                if (operation == "allocate") return runtime("alloc", operand);
                if (operation == "load") return op("load", args.at(0) + " " + operand);
                if (operation == "empty") return op("eq", op("load", args.at(0)) + " 0");
                if (operation == "checked" || operation == "forward") {
                    const auto suffix = operand.find(' ');
                    const auto result = suffix == string::npos ? runtime(operand, operands) :
                        runtime(operand.substr(0, suffix), operands + operand.substr(suffix));
                    return operation == "checked" ? checked(result, true) : result;
                }
                const auto& nodes = std::get<call_expression>(syntax(n)).arguments;
                const auto layout = [&](std::size_t index) -> string_view {
                    const auto type = bound(nodes.at(index)).converted_type();
                    if (is_text(type)) return "text";
                    for (const auto& builtin : builtin_types)
                        if (type == builtin.type) return builtin.name;
                    return hosted_abi::storage(context, type);
                };
                if (auto result = jvav::word::expand(*this, operation, args, layout)) return *result;
                unsupported(n);
            }

            string call(node_id n, const call_expression& call) {
                auto id = file.symbol_for(n);
                auto type = bound(n).type;
                std::vector<string> args(call.arguments.size());
                auto outer = std::move(inputs);
                inputs.resize(args.size());
                for (std::size_t i = 0; i < args.size(); ++i) {
                    auto index = call.evaluation_order.empty() ? i : call.evaluation_order.at(i);
                    args.at(index) = expression(call.arguments[index]);
                    inputs[index] = args[index];
                }
                inputs = std::move(outer);
                string operands;
                for (auto& arg : args) operands += " " + arg;

                if (call.instruction == instruction_kind::array_construct) {
                    if (type != array_of(type_symbol::byte_type)) unsupported(n);
                    const auto count = convert(args.front(), bound(call.arguments.front()).converted_type(), usize_type);
                    const auto bytes = runtime("alloc", count);
                    const auto array = runtime("alloc", "16");
                    line("store " + array + " " + count);
                    line("store " + array + " " + bytes + " 8");
                    return array;
                }
                if (call.instruction == instruction_kind::span_array && bound(call.arguments.front()).type == array_of(type_symbol::byte_type)) return args.at(0);
                if (id && id->file_index < module.sources.size())
                    return checked(op("call", module.function(*id) + operands));
                if (id && context.function_syntax(*id).resumable()) unsupported(n);
                if (id || text_instruction(call.instruction)) {
                    string_view adapter;
                    if (id) adapter = hosted_abi::resolve(context, *id);
                    else if (call.instruction == instruction_kind::text_construct) adapter = "identity";
                    else if (call.instruction == instruction_kind::text_size) adapter = "load 0";
                    else if (call.instruction == instruction_kind::text_slice) adapter = "forward slice";
                    else if (call.instruction == instruction_kind::text_empty) adapter = "empty";
                    return library_call(n, adapter, args, operands);
                }
                if (call.assemble_fields || call.uninitialized || context.declarations.is_variant(type)) {
                    auto& record = context.declarations.native_definition(type);
                    auto p = runtime("alloc", to_string((record.fields.size() + 1) * 8));
                    for (std::size_t i = 0; i < args.size(); ++i)
                        line("store " + p + " " + args[i] + " " + to_string(i * 8));
                    return p;
                }
                unsupported(n);
            }

            string convert(string v, type_symbol from, type_symbol to) {
                if (from == to) return v;
                if (to == type_symbol::char8 || to == type_symbol::byte_type) return op("byte", v);
                if (to == type_symbol::integer) return op("word", v);
                if (from == type_symbol::integer) return op("signed", v);
                return v;
            }

            string field_base(node_id n) {
                if (auto unary = std::get_if<unary_expression>(&syntax(n))) return expression(unary->operand);
                return local(file.symbol_for(n).value());
            }

            string read_field(node_id n) {
                auto& field = bound(n).operation.value();
                auto t = field.operand_type;
                auto base = field_base(n);
                if (context.declarations.is_data_enum(t)) return op("load", base + " 8");
                if (is_optional(t)) return op("ne", base + " 0");
                const auto layout = hosted_abi::storage(context, t);
                if (layout == "first_word" || t == array_of(type_symbol::byte_type)) return op("load", base);
                if (layout == "identity") return base;
                return op("load", base + " " + to_string(field.field_index * 8));
            }

            string assign(const assignment_expression& a) {
                auto value = op("move", expression(a.value));
                if (auto sub = std::get_if<subscript_expression>(&syntax(a.target))) {
                    if (a.operation != kind::equals) unsupported(a.target);
                    auto base = expression(sub->array);
                    auto index = expression(sub->index);
                    return runtime("put", base + " " + index + " " + value);
                }
                const auto& field = bound(a.target).operation;
                string dest, offset;
                if (field) {
                    dest = op("move", field_base(a.target));
                    offset = " " + to_string(field->field_index * 8);
                } else dest = local(file.symbol_for(a.target).value());
                string previous;
                if (a.operation != kind::equals) previous = op(field ? "load" : "move", dest + offset);
                if (!previous.empty()) {
                    auto k = static_cast<kind>(int(a.operation) - int(kind::plus_equals) + int(kind::plus));
                    value = arithmetic(k, bound(a.target).type, previous, value);
                }
                line((field ? "store " : "move ") + dest + " " + value + offset);
                return a.postfix ? previous : value;
            }

            string value(node_id n) {
                const auto& node = syntax(n);
                const auto& b = bound(n);
                if (std::holds_alternative<caught_value>(node)) {
                    if (b.type == type_symbol::exception_type) return "caught";
                    return op("sub", "caught " + to_string(context.declarations.definition(b.type).first_exception));
                }
                if (auto p = std::get_if<parenthesized_expression>(&node)) return expression(p->expression);
                if (auto p = std::get_if<call_expression>(&node)) return call(n, *p);
                if (auto p = std::get_if<binary_expression>(&node)) return binary(n, *p);
                if (auto p = std::get_if<assignment_expression>(&node)) return assign(*p);
                if (auto p = std::get_if<match_statement>(&node)) return select(n, *p);
                if (auto p = std::get_if<subscript_expression>(&node)) {
                    auto base = expression(p->array);
                    if (!is_text(bound(p->array).type) && bound(p->array).type != array_of(type_symbol::byte_type)) unsupported(n);
                    return runtime("char", base + " " + expression(p->index));
                }
                if (auto p = std::get_if<unary_expression>(&node)) {
                    if (p->operation == kind::dot && b.operation->operand_type == type_symbol::exception_type)
                        return describe(expression(p->operand), static_cast<exception_property>(b.operation->field_index));
                    if (p->operation == kind::dot) return read_field(n);
                    auto v = expression(p->operand);
                    if (p->cast == cast_kind::test || p->cast == cast_kind::negated_test) {
                        if (is_enum_type(b.operation->exception_enum)) {
                            const auto& type = context.declarations.definition(b.operation->exception_enum);
                            auto match = matches(v, { type.first_exception, type.first_exception + static_cast<std::int32_t>(type.members.size()) - 1 });
                            return p->cast == cast_kind::test ? match : op("xor", match + " 1");
                        }
                        auto type = b.operation.value().dynamic_target;
                        auto tag = context.declarations.native_definition(type).variant_index;
                        return op(p->cast == cast_kind::test ? "eq" : "ne", op("load", v) + " " + to_string(tag));
                    }
                    switch (p->operation) {
                    case kind::open_parenthesis: return convert(v, bound(p->operand).type, b.type);
                    case kind::unwrap: return runtime("unwrap", v);
                    case kind::plus: return v;
                    case kind::minus: return arithmetic(kind::minus, b.type, "0", v);
                    case kind::bang: return op("xor", v + " 1");
                    case kind::tilde: return arithmetic(kind::hat, b.type, v, "-1");
                    default: unsupported(n);
                    }
                }
                if (auto p = std::get_if<default_argument>(&node); p && p->from) return inputs.at(*p->from);
                if (std::holds_alternative<null_expression>(node)) return "0";
                if (b.operation && b.operation->operation == kind::dot) return read_field(n);
                if (auto id = file.symbol_for(n)) return op("move", local(*id));
                if (b.variant_index) {
                    auto box = runtime("alloc", "16");
                    line("store " + box + " " + to_string(*b.variant_index));
                    return box;
                }
                return constant(n);
            }

            string expression(node_id n) {
                const auto& b = bound(n);
                auto result = value(n);
                if (b.narrowed_from != type_symbol::error) result = runtime("unwrap", result);
                if (b.conversion == implicit_conversion::optional_wrap) return runtime("box", result);
                if (b.conversion == implicit_conversion::variant_wrap) {
                    auto index = context.declarations.native_definition(b.type).variant_index;
                    auto box = runtime("alloc", "16");
                    line("store " + box + " " + to_string(index));
                    line("store " + box + " " + result + " 8");
                    return is_optional(b.converted_type()) ? runtime("box", box) : box;
                }
                if (b.conversion == implicit_conversion::integer_width_change)
                    return convert(result, b.type, b.converted_type());
                return result;
            }

            void statement(node_id n) {
                if (auto var = std::get_if<variable_declaration>(&syntax(n))) {
                    auto value = expression(var->initializer);
                    line("move " + local(file.symbol_for(n).value()) + " " + value);
                } else if (auto expr = std::get_if<expression_statement>(&syntax(n))) expression(expr->expression);
                else expression(n);
            }

            void terminate(const block_terminator& term) {
                if (auto edge = std::get_if<jump>(&term)) line("jump " + block_name(edge->target));
                else if (auto branch = std::get_if<conditional_jump>(&term)) {
                    auto test = expression(branch->condition);
                    line("zero " + test + " " + block_name(branch->if_false));
                    line("jump " + block_name(branch->if_true));
                } else if (auto ret = std::get_if<return_terminator>(&term)) {
                    auto value = std::get<return_statement>(syntax(ret->statement)).expression;
                    line("return " + (value ? expression(*value) : "0"));
                } else if (auto raise = std::get_if<throw_terminator>(&term)) {
                    auto code = error(raise->expression);
                    line("store @.error " + code);
                    propagate(code);
                } else line(std::holds_alternative<end_of_body>(term) ? "return 0" : "trap");
            }

        public:
            hosted_function(hosted_module& module, symbol_id id)
                : module(module), context(module.context), file(context.files[id.file_index]),
                  source(module.sources[id.file_index]), fn(std::get<function_symbol>(context[id].value)) {}

            void emit(symbol_id id) {
                auto graph = file.flow_for(fn.declaration);
                if (!graph) unsupported(fn.declaration);
                string header = "local " + module.function(id);
                for (auto param : fn.parameters) header += " " + local(param);
                line(header);
                for (auto& bb : graph->blocks) if (bb.reachable) {
                    for (auto n : bb.operations)
                        if (std::holds_alternative<variable_declaration>(syntax(n)))
                            line("move " + local(file.symbol_for(n).value()) + " 0");
                }
                line("jump " + block_name(graph->entry));
                for (std::size_t i = 0; i < graph->blocks.size(); ++i) {
                    block = &graph->blocks[i];
                    if (!block->reachable) continue;
                    line("label b" + to_string(i));
                    for (auto n : block->operations) statement(n);
                    terminate(block->terminator);
                }
                line("end");
            }
        };
    }

    static bool needs_hosted_runtime(const compilation_context& context, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            const auto& file = context.files.at(i);
            if (file.syntax.has_exception_syntax) return true;
            for (std::size_t j = 0; j < file.syntax.tree.nodes.size(); ++j) {
                const auto& syntax = file.syntax.tree.nodes[j].value;
                if (auto type = std::get_if<native_type_declaration>(&syntax);
                    type && (type->is_class || !type->variants.empty())) return true;
                auto id = file.symbol_for(node_id{j});
                if (!id || id->file_index < count) continue;
                if (std::holds_alternative<function_symbol>(context[*id].value) && !hosted_abi::resolve(context, *id).empty()) return true;
            }
        }
        return false;
    }

    std::optional<std::string> lower_hosted_program(const compilation_context& context, symbol_id entry,
            std::span<const string_view> sources) {
        if (context.find_function("main") != entry || !context.runtime_parameters(entry).empty() ||
            context.function_syntax(entry).external() || !needs_hosted_runtime(context, sources.size())) return {};
        const auto result = std::get<function_symbol>(context[entry].value).return_type;
        if (result != type_symbol::integer && result != type_symbol::void_type) return {};
        hosted_module module{context, sources};
        const auto plan = plan_process_entry(context, entry);
        module.code = "export main argc argv\nword count argc\nstore @.argc count\nstore @.argv argv\n"
            "call result " + module.function(entry) + "\nload code @.error\nne failed code 0\nzero failed done\ntrap\nlabel done\n";
        module.code += plan && plan->returns_void ? "return 0\nend\n" : "return result\nend\n";
        for (std::size_t i = 0; i < module.pending.size(); ++i) {
            const auto id = module.pending[i];
            hosted_function(module, id).emit(id);
        }
        module.emit_host_status();
        return module.globals + module.code;
    }
}
