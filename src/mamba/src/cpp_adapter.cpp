#include "cpp_imports.h"

#include <algorithm>
#include <map>

namespace mamba::cpp {
    // Only these spellings reach generated C++. In particular, never splice
    // template argument text from a Jvav document into the adapter.
    const std::map<std::string, std::string> scalar_types{
        {"int", "int"}, {"uint32", "std::uint32_t"}, {"int64", "std::int64_t"}, {"uint64", "std::uint64_t"},
        {"int8", "std::int8_t"}, {"uint8", "std::uint8_t"}, {"byte", "std::uint8_t"}, {"int16", "std::int16_t"}, {"uint16", "std::uint16_t"},
        {"usize", "std::size_t"}, {"char", "char"}, {"float", "float"}, {"double", "double"}, {"bool", "bool"}, {"string", "std::string"}
    };

    std::string specialize(std::string name, std::span<const std::string> types, bool native) {
        if (types.empty()) return name;
        for (std::size_t i = 0; i < types.size(); ++i) {
            name += i ? ", " : "<";
            name += native ? scalar_types.at(types[i]) : types[i];
        }
        return name + ">";
    }

    std::string invocation(std::string target, const std::string& method,
                           std::span<const std::string> arguments, bool checked) {
        if (method == "_cpp_assign") {
            const auto slot = checked ? ".at(" + arguments[0] + ")" : "[" + arguments[0] + "]";
            return "static_cast<void>(" + target + slot + " = " + arguments[1] + ")";
        }
        if (!method.empty()) target += "." + method;
        target += "(";
        for (std::size_t i = 0; i < arguments.size(); ++i) {
            if (i) target += ", ";
            target += arguments[i];
        }
        return target + ")";
    }

    namespace {
        const char* support = R"jvav(namespace cpp

import std.memory
import std.io.buffer
import std.text.utf8

enum cpp_error { out_of_range, allocation_failed, length_error, other }

private fun _cpp_check(status: int) {
    if (status == 0) return
    if (status == 1) throw cpp_error.out_of_range
    if (status == 2) throw cpp_error.allocation_failed
    if (status == 3) throw cpp_error.length_error
    throw cpp_error.other
}

)jvav";

        const char* ownership = R"jvav(class _cpp_region
extern "C" unsafe fun jvav_cpp_region(address: void*, destroy: (void*, usize) -> void): _cpp_region
struct _cpp_type<T> { val marker: int }

)jvav";

        // C++ receives an owning copy. No pointer to a managed object, view
        // or temporary may outlive the call, even if an exception is thrown.
        const char* text_input = R"jvav(private fun _cpp_bytes(value: string_view): byte_buffer {
    val buffer = memory_buffer(value.size())
    val bytes = buffer.bytes
    for (var i: usize = 0; i < bytes.length && i < value.size(); i += 1) bytes[i] = value[i]
    return buffer
}

)jvav";

        const char* text_output = R"jvav(extern "C" unsafe fun jvav_cpp_text_free(data: byte*)
private fun _cpp_string(data: byte*, length: usize): string {
    unsafe {
        if (!is_valid_utf8(span<view byte>(data, length))) {
            jvav_cpp_text_free(data)
            throw cpp_error.other
        }
        val value = string(string_view(data as view void* as view char8*, length))
        jvav_cpp_text_free(data)
        return value
    }
}

)jvav";

        const char* text_copy = R"cpp(extern "C" void jvav_cpp_text_free(std::uint8_t* data) noexcept { delete[] data; }
namespace {
void jvav_cpp_text_copy(std::uint8_t** out, std::size_t* size, const std::string& value) {
    auto* bytes = new std::uint8_t[value.size()];
    std::memcpy(bytes, value.data(), value.size());
    *size = value.size();
    *out = bytes;
}
}
)cpp";

        const char* boundary = R"cpp(#include <cstddef>
#include <cstdint>
#include <new>
#include <stdexcept>
#include <cstring>
#include <string>
#include <type_traits>

namespace {
template<class F> int jvav_cpp_try(F run) noexcept {
    try { run(); return 0; }
    catch (const std::out_of_range&) { return 1; }
    catch (const std::bad_alloc&) { return 2; }
    catch (const std::length_error&) { return 3; }
    catch (...) { return 4; }
}
}
)cpp";

        void append(std::string& list, const std::string& next) {
            if (!list.empty()) list += ", ";
            list += next;
        }

        struct generator {
            std::string& source;
            std::string& adapter;
            std::map<std::size_t, c_origin>& origins;
            const std::map<std::string, std::string>& objects;
            std::map<std::string, std::string> deleters;
            std::string helpers;
            std::size_t serial = 0;
            bool input_text = false, output_text = false;

            void name(const std::string& text, const c_origin& origin) {
                if (!origin.path.empty()) origins.emplace(source.size(), origin);
                source += text;
            }

            void member(const binding& record, operation& op, const std::string& helper,
                        const std::vector<std::string>& parameters) {
                const bool ctor = op.name.empty();
                const auto result = ctor ? specialize(record.name, parameters, false) : op.result;
                std::string signature, args, inferred;
                if (!ctor) args = "this";
                else if (!parameters.empty()) args = "_cpp_type<" + result + ">(0)";
                for (const auto& param : op.parameters) {
                    if (param.inferred) append(inferred, param.type);
                    append(signature, param.name + ": " + param.type);
                    append(args, param.name);
                }
                source += "    ";
                if (ctor) source += "static ";
                if ((!record.trusted || !op.instances.empty()) && op.safety != call_safety::checked) source += "unsafe ";
                source += "fun ";
                op.declaration = source.size();
                if (ctor) {
                    auto origin = op.origin.path.empty() ? record.origin : op.origin;
                    origin.identifier = record.origin.identifier.empty() ? record.name : record.origin.identifier;
                    name("_cpp_construct" + std::to_string(op.parameters.size()), origin);
                } else name(op.name, op.origin);
                if (!inferred.empty()) source += "<" + inferred + ">";
                source += "(" + signature + ")";
                if (result != "void" && !result.empty()) source += ": " + result;
                source += " { ";
                if (result != "void") source += "return ";
                source += helper + "(" + args + ") ";
                source += "}\n";
            }

            const std::string& deleter(const std::string& native) {
                auto& symbol = deleters[native];
                if (!symbol.empty()) return symbol;
                symbol = "jvav_cpp_destroy_" + std::to_string(serial++);
                adapter += "static_assert(std::is_nothrow_destructible_v<" + native + ">);\n";
                adapter += "extern \"C\" void " + symbol + "(void* p, std::size_t) noexcept { delete static_cast<" + native + "*>(p); }\n";
                helpers += "extern \"C\" unsafe fun " + symbol + "(p: void*, length: usize)\n";
                helpers += "private noexcept fun _" + symbol + "(p: void*, length: usize) { unsafe { " + symbol + "(p, length) } }\n";
                return symbol;
            }

            // The public method retains its ordinary Jvav signature. Overloads
            // of its private helper select the concrete C++ instantiation.
            // A type tag disambiguates even zero-argument constructors.
            void bridge(operation& op, const std::string& helper, const std::string& native,
                        const std::string& owner, std::span<const std::string> types,
                        const std::string& selected = {}, std::span<const std::string> actual = {}) {
                const bool ctor = op.name.empty();
                const bool free = owner.empty();
                const auto symbol = "jvav_cpp_call_" + std::to_string(serial++);
                const auto result = ctor ? owner : !selected.empty() ? selected : op.result == "T" && !types.empty() ? types.front() : op.result;
                const bool object_result = ctor || objects.contains(result);
                const auto destroy = object_result ? deleter(ctor ? native : objects.at(result)) : std::string{};
                const auto storage = result == "bool" ? "uint8" : result;
                std::string signature, extern_args, wrapper, call, invoke, buffers;
                std::vector<std::string> args;
                if (ctor) {
                    if (!types.empty()) signature = "_type: _cpp_type<" + owner + ">";
                } else if (!free) {
                    signature = "_self: " + owner;
                    extern_args = "_p: void*";
                    wrapper = "void* p";
                    call = "_self._cpp_address";
                }
                for (std::size_t i = 0; i < op.parameters.size(); ++i) {
                    const auto& param = op.parameters[i];
                    const auto& type = !actual.empty() ? actual[i] : param.type == "T" && !types.empty() ? types.front() : param.type;
                    const auto arg = "a" + std::to_string(i);
                    append(signature, param.name + ": " + type);
                    if (const auto object = objects.find(type); object != objects.end()) {
                        append(extern_args, arg + ": void*");
                        append(wrapper, "void* " + arg);
                        append(call, param.name + "._cpp_address");
                        args.push_back("*static_cast<::" + object->second + "*>(" + arg + ")");
                        continue;
                    }
                    if (type == "string") {
                        if (!input_text) {
                            input_text = true;
                            helpers += text_input;
                        }
                        const auto buffer = "_bytes" + std::to_string(i);
                        buffers += "    val " + buffer + " = _cpp_bytes(" + param.name + ")\n";
                        append(extern_args, arg + ": byte*, " + arg + "_size: usize");
                        append(wrapper, "const std::uint8_t* " + arg + ", std::size_t " + arg + "_size");
                        append(call, buffer + ".bytes.data, " + buffer + ".bytes.length");
                        args.push_back("std::string(reinterpret_cast<const char*>(" + arg + "), " + arg + "_size)");
                        continue;
                    }
                    append(extern_args, arg + ": " + type);
                    append(wrapper, scalar_types.at(type) + " " + arg);
                    append(call, param.name);
                    // Match the value category checked by the expression probe.
                    args.push_back("static_cast<" + scalar_types.at(type) + ">(" + arg + ")");
                }
                if (result == "string") {
                    if (!output_text) {
                        output_text = true;
                        helpers += text_output;
                        adapter += text_copy;
                    }
                    append(extern_args, "_out: byte**, _length: usize*");
                    append(wrapper, "std::uint8_t** out, std::size_t* size");
                    append(call, "&_result, &_length");
                } else if (result != "void") {
                    append(extern_args, object_result ? "_out: void**" : "_out: " + storage + "*");
                    append(wrapper, object_result ? "void** out" : scalar_types.at(storage) + "* out");
                    append(call, "&_result");
                }
                if (ctor) invoke = invocation("new ::" + native, {}, args);
                else if (free) invoke = invocation("::" + native, {}, args);
                else invoke = invocation("object", op.name, args, op.instances.empty());
                // Direct initialization preserves guaranteed elision for a
                // factory returning a non-copyable, non-movable class.
                if (object_result && !ctor) invoke = "new ::" + objects.at(result) + "(" + invoke + ")";
                if (result != "string" && result != "void") invoke = "*out = " + invoke;
                adapter += "extern \"C\" int " + symbol + "(" + wrapper + ") noexcept {\n    return jvav_cpp_try([&]{\n";
                if (!ctor && !free) adapter += "        auto& object = *static_cast<" + native + "*>(p);\n";
                if (op.requires_element) adapter += "        if (object.empty()) throw std::out_of_range(\"empty container\");\n";
                if (result == "string") invoke = "jvav_cpp_text_copy(out, size, " + invoke + ")";
                adapter += "        " + invoke + ";\n    });\n}\n";
                helpers += "extern \"C\" unsafe fun " + symbol + "(" + extern_args + "): int\n";
                if (free) {
                    if (op.safety != call_safety::checked) source += "unsafe ";
                    source += "fun ";
                    op.declaration = source.size();
                    name(op.name, op.origin);
                } else helpers += "private fun " + helper;
                auto& body = free ? source : helpers;
                body += "(" + signature + ")";
                if (result != "void") body += ": " + result;
                if (op.safety == call_safety::ordered_bounds) body += " unsafe requires arg1 <= arg2";
                if (op.safety == call_safety::representable_magnitudes) {
                    // std::gcd requires both absolute values to fit the common type.
                    const std::string minimum = result == "int" ? "-2147483648" : "-9223372036854775808";
                    body += " unsafe requires arg0 > " + minimum + " && arg1 > " + minimum;
                }
                body += " {\n" + buffers;
                if (object_result) body += "    var _result: void* = null\n";
                else if (result == "string") body += "    var _result: byte* = null\n    var _length: usize = 0\n";
                else if (result != "void") body += "    var _result: " + storage + " = 0\n";
                body += "    unsafe {\n        _cpp_check(" + symbol + "(" + call + "))\n";
                if (object_result) body += "        return " + result + "(jvav_cpp_region(_result, _" + destroy + "), _result)\n";
                body += "    }\n";
                if (result == "string") body += "    return _cpp_string(_result, _length)\n";
                else if (!object_result && result != "void") body += result == "bool" ? "    return _result != 0\n" : "    return _result\n";
                body += "}\n";
            }

            void generate(binding& record, const cpp_template_uses& arguments) {
                std::vector<std::string> parameters;
                for (std::size_t i = 0; i < record.arity; ++i)
                    parameters.push_back(i ? "T" + std::to_string(i) : "T");
                source += "class ";
                name(record.name, record.origin);
                source += specialize("", parameters, false);
                source += " {\n    val _cpp_owner: _cpp_region\n    val _cpp_address: void*\n";
                const auto prefix = "_cpp_" + record.name + "_";
                for (std::size_t i = 0; i < record.operations.size(); ++i)
                    member(record, record.operations[i], prefix + std::to_string(i), parameters);
                source += "}\n";

                // Declared methods share a signature. Other calls get only the
                // concrete overloads selected by the host C++ compiler.
                std::set<std::vector<std::string>> instances;
                for (const auto& op : record.operations)
                    for (const auto& [call, result] : op.instances) instances.insert(call.owner);
                if (!record.arity) instances.emplace();
                else if (record.arity == 1 && std::ranges::any_of(record.operations, [](const auto& op) {
                    return op.instances.empty();
                })) {
                    if (const auto found = arguments.find(record.name); found != arguments.end()) {
                        for (const auto& [type, native] : scalar_types) {
                            if (type == "usize" || type == "bool") continue;
                            if (found->second.contains("") || found->second.contains(type)) instances.emplace(1, type);
                        }
                    }
                }
                for (const auto& types : instances) {
                    const auto native = specialize(record.qualified, types, true);
                    const auto owner = specialize(record.name, types, false);
                    for (std::size_t i = 0; i < record.operations.size(); ++i) {
                        auto& op = record.operations[i];
                        const auto emit = [&](const std::string& result, std::span<const std::string> actual) {
                            bridge(op, prefix + std::to_string(i), native, owner, types, result, actual);
                        };
                        if (op.instances.empty()) emit({}, {});
                        else for (const auto& [call, result] : op.instances)
                            if (call.owner == types) emit(result, call.arguments);
                    }
                }
            }

            void streams(const std::string& path);
        };

        void generator::streams(const std::string& path) {
            source += "struct ostream { val channel: int }\n";
            int channel = 0;
            for (const std::string id : {"cout", "cerr", "clog"}) {
                source += "constexpr val ";
                name(id, {path, "std::ostream& std::" + id, std::string::npos});
                source += ": ostream = ostream(" + std::to_string(++channel) + ")\n";
            }
            adapter += R"cpp(namespace {
std::ostream& jvav_cpp_stream(int channel) {
    if (channel == 1) return std::cout;
    if (channel == 2) return std::cerr;
    return std::clog;
}
}
)cpp";
            for (const auto& [type, native] : scalar_types) {
                if (type == "usize" || type == "string") continue;
                const auto symbol = "jvav_cpp_stream_" + type;
                adapter += "extern \"C\" int " + symbol + "(int channel, " + native + " value) noexcept {\n"
                    "    return jvav_cpp_try([&]{ jvav_cpp_stream(channel) << value; });\n}\n";
                helpers += "extern \"C\" unsafe fun " + symbol + "(channel: int, value: " + type + "): int\n";
                source += "fun _cpp_insert(stream: ostream, value: " + type + "): ostream {\n"
                    "    unsafe { _cpp_check(" + symbol + "(stream.channel, value)) }\n    return stream\n}\n";
            }
            adapter += R"cpp(extern "C" int jvav_cpp_stream_text(int channel, const std::uint8_t* data, std::size_t size) noexcept {
    return jvav_cpp_try([&]{ jvav_cpp_stream(channel).write(reinterpret_cast<const char*>(data), size); });
}
extern "C" int jvav_cpp_stream_endl(int channel) noexcept {
    return jvav_cpp_try([&]{ jvav_cpp_stream(channel) << std::endl; });
}
)cpp";
            source += R"jvav(extern "C" unsafe fun jvav_cpp_stream_text(channel: int, data: byte*, length: usize): int
extern "C" unsafe fun jvav_cpp_stream_endl(channel: int): int
struct stream_endl { val marker: int }
constexpr val endl: stream_endl = stream_endl(0)
fun _cpp_insert(stream: ostream, value: stream_endl): ostream {
    unsafe { _cpp_check(jvav_cpp_stream_endl(stream.channel)) }
    return stream
}
fun _cpp_insert(stream: ostream, value: string_view): ostream {
    var buffer: byte[256] = {}
    val bytes = span<byte>(buffer)
    var index: usize = 0
    while (index < value.size()) {
        var n: usize = 0
        while (n < bytes.length && index < value.size()) {
            bytes[n] = value[index]
            index += 1
            n += 1
        }
        unsafe { _cpp_check(jvav_cpp_stream_text(stream.channel, &buffer[0], n)) }
    }
    return stream
}
)jvav";
        }
    }

    void generate_adapter(cpp_header_index& index, interface& api, const cpp_template_uses& arguments) {
        auto& bindings = index.declarations;
        generator output{bindings.source, index.adapter, bindings.origins, api.objects};
        bindings.source = support;
        if (!api.classes.empty()) bindings.source += ownership;
        index.adapter += boundary;
        for (auto& type : api.classes) output.generate(type, arguments);
        for (auto& [qualified, function] : api.functions) output.bridge(function, {}, qualified, {}, {});
        if (!api.iostream.empty()) output.streams(api.iostream);
        bindings.source += output.helpers;
    }
} // namespace mamba::cpp
