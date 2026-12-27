#include "objc_headers.h"
#include "clang_ast.h"
#include <messages.h>

#include <algorithm>
#include <filesystem>
#include <exception>
#include <stdexcept>

#ifdef MAMBA_OBJC_INDEX
#include <clang-c/Index.h>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#endif

namespace mamba {
    namespace fs = std::filesystem;

#ifndef MAMBA_OBJC_INDEX
    std::string objc_framework_directory() { return {}; }

    std::shared_ptr<objc_environment> read_objc_headers(std::span<const std::string>, std::span<const std::string>, const language_pack& language) {
        throw std::invalid_argument(language(msg::objc_header_host));
    }

    objc_bindings bind_objc_headers(const objc_environment&, std::span<const std::string_view>, bool) { return {}; }
#else
    namespace {
        std::string developer_path(const char* command) {
            std::unique_ptr<FILE, decltype(&pclose)> stream(popen(command, "r"), pclose);
            char path[4096];
            if (!stream || !fgets(path, sizeof(path), stream.get())) return {};
            return std::string(path).substr(0, std::string_view(path).find_first_of("\r\n"));
        }

        std::string sdk_root() {
            if (const auto* root = std::getenv("SDKROOT"); root && fs::is_directory(root)) return root;
            static const auto sdk = developer_path("/usr/bin/xcrun --sdk macosx --show-sdk-path");
            return sdk;
        }

        // Load the selected developer toolchain only for an Objective-C import.
        // An installed compiler or LSP must not depend on the build host's LLVM.
        struct clang_api {
            void* library;
            template<class T> T symbol(const char* name) const {
                if (auto address = dlsym(library, name)) return reinterpret_cast<T>(address);
                throw std::runtime_error(std::string("libclang: ") + name);
            }

#define OBJC_CLANG(name) decltype(&::clang_##name) name = symbol<decltype(&::clang_##name)>("clang_" #name)
            OBJC_CLANG(createIndex);
            OBJC_CLANG(disposeIndex);
            OBJC_CLANG(parseTranslationUnit);
            OBJC_CLANG(disposeTranslationUnit);
            OBJC_CLANG(getTranslationUnitCursor);
            OBJC_CLANG(visitChildren);
            OBJC_CLANG(getInclusions);
            OBJC_CLANG(getFileName);
            OBJC_CLANG(getCString);
            OBJC_CLANG(disposeString);
            OBJC_CLANG(getNumDiagnostics);
            OBJC_CLANG(getDiagnostic);
            OBJC_CLANG(getDiagnosticSeverity);
            OBJC_CLANG(getDiagnosticSpelling);
            OBJC_CLANG(disposeDiagnostic);
            OBJC_CLANG(getCursorSpelling);
            OBJC_CLANG(getCursorAvailability);
            OBJC_CLANG(getCursorLocation);
            OBJC_CLANG(getExpansionLocation);
            OBJC_CLANG(Cursor_getSpellingNameRange);
            OBJC_CLANG(getRangeStart);
            OBJC_CLANG(getCursorType);
            OBJC_CLANG(getCursorResultType);
            OBJC_CLANG(Cursor_isVariadic);
            OBJC_CLANG(Cursor_getNumArguments);
            OBJC_CLANG(Cursor_getArgument);
            OBJC_CLANG(getTypeSpelling);
            OBJC_CLANG(getCanonicalType);
            OBJC_CLANG(getPointeeType);
            OBJC_CLANG(getTypeDeclaration);
            OBJC_CLANG(isConstQualifiedType);
#undef OBJC_CLANG

            std::string string(CXString s) const {
                const auto* p = getCString(s);
                std::string result = p ? p : "";
                disposeString(s);
                return result;
            }

            std::string name(CXCursor cursor) const { return string(getCursorSpelling(cursor)); }

            c_origin origin(CXCursor cursor, std::string spelling, std::string identifier) const {
                CXFile file = nullptr;
                unsigned offset = 0;
                getExpansionLocation(getRangeStart(Cursor_getSpellingNameRange(cursor, 0, 0)), &file, nullptr, nullptr, &offset);
                if (!file) getExpansionLocation(getCursorLocation(cursor), &file, nullptr, nullptr, &offset);
                return {file ? string(getFileName(file)) : "", std::move(spelling), offset, 0, std::move(identifier)};
            }
        };

        struct value_type {
            std::string jvav, native;
            bool object = false;
        };

        value_type translate(const clang_api& api, CXType type, bool result) {
            const auto spelling = api.string(api.getTypeSpelling(type));
            if (result && (spelling == "instancetype" || spelling.starts_with("instancetype "))) return {"instancetype", "void *", true};
            if (spelling == "BOOL") return {"bool", "_Bool"};
            const auto canonical = api.getCanonicalType(type);
            switch (canonical.kind) {
            case CXType_Void: return {"void", "void"};
            case CXType_Bool: return {"bool", "_Bool"};
            case CXType_Char_S: case CXType_Char_U: return {"char", "char"};
            case CXType_SChar: return {"int8", "signed char"};
            case CXType_UChar: return {"uint8", "unsigned char"};
            case CXType_Short: return {"int16", "short"};
            case CXType_UShort: return {"uint16", "unsigned short"};
            case CXType_Int: return {"int", "int"};
            case CXType_UInt: return {"uint32", "unsigned int"};
            case CXType_Long: return {"int64", "long"};
            case CXType_ULong: return {"usize", "unsigned long"};
            case CXType_LongLong: return {"int64", "long long"};
            case CXType_ULongLong: return {"uint64", "unsigned long long"};
            case CXType_Float: return {"float", "float"};
            case CXType_Double: return {"double", "double"};
            case CXType_Pointer: {
                const auto element = api.getPointeeType(canonical);
                if (!result && api.isConstQualifiedType(element) && (element.kind == CXType_Char_S || element.kind == CXType_Char_U))
                    return {"view char*", "const char *"};
                return {};
            }
            case CXType_ObjCObjectPointer: case CXType_ObjCId: case CXType_ObjCTypeParam: {
                auto name = api.name(api.getTypeDeclaration(api.getPointeeType(canonical)));
                if (name.empty() || name == "id" || name == "Class") name = "objc_object";
                return {name, "void *", true};
            }
            default: return {};
            }
        }

        struct parameter {
            std::string label, part;
            value_type type;
        };
        struct method {
            std::string name, selector;
            bool is_static;
            value_type result;
            std::vector<parameter> arguments;
            c_origin origin;
        };
        struct interface_decl {
            c_origin origin;
            std::string base;
            std::map<std::pair<bool, std::string>, method> methods;
        };

        bool available(const clang_api& api, CXCursor cursor) {
            const auto state = api.getCursorAvailability(cursor);
            return state == CXAvailability_Available || state == CXAvailability_Deprecated;
        }

        void read_method(const clang_api& api, CXCursor cursor, interface_decl& owner) {
            if (!available(api, cursor) || api.Cursor_isVariadic(cursor)) return;
            const auto selector = api.name(cursor);
            const auto first = selector.substr(0, selector.find(':'));
            // Allocation and initialization must not be split across ARC calls.
            if (!clang_ast::identifier(first) || first.starts_with('_') || first == "alloc" || first == "allocWithZone" ||
                first == "release" || first == "retain" || first == "autorelease" || first == "dealloc" || first == "retainCount" ||
                (first.starts_with("init") && (first.size() == 4 || first[4] < 'a' || first[4] > 'z'))) return;
            const bool is_static = cursor.kind == CXCursor_ObjCClassMethodDecl;
            const auto result = api.getCursorResultType(cursor);
            method m{first, selector, is_static, translate(api, result, true)};
            if (m.result.jvav.empty()) return;
            if (is_static && first == "new" && m.result.object) m.result.jvav = "instancetype";
            auto spelling = std::string(is_static ? "+ (" : "- (") + api.string(api.getTypeSpelling(result)) + ")";
            const int count = api.Cursor_getNumArguments(cursor);
            if (count < 0 || std::ranges::count(selector, ':') != count) return;
            std::set<std::string> labels;
            std::size_t start = 0;
            if (!count) spelling += first;
            for (int i = 0; i < count; ++i) {
                const auto end = selector.find(':', start);
                auto part = selector.substr(start, end - start);
                start = end + 1;
                const auto arg = api.Cursor_getArgument(cursor, i);
                const auto type = api.getCursorType(arg);
                auto mapped = translate(api, type, false);
                if (mapped.jvav.empty() || !clang_ast::identifier(part)) return;
                auto label = i ? part : api.name(arg);
                if (!clang_ast::identifier(label) || label.starts_with('_') || label == "this" || label == "null" ||
                    label == "true" || label == "false" || labels.contains(label)) label = "arg" + std::to_string(i);
                if (!labels.insert(label).second) return;
                if (i) spelling += " ";
                spelling += part + ":(" + api.string(api.getTypeSpelling(type)) + ")" + api.name(arg);
                m.arguments.push_back({std::move(label), std::move(part), std::move(mapped)});
            }
            m.origin = api.origin(cursor, spelling + ";", first);
            owner.methods.insert_or_assign(std::pair{is_static, selector}, std::move(m));
        }
    }

    struct objc_environment {
        std::string imports;
        std::map<std::string, interface_decl> classes;
        std::set<std::string> dependencies, direct_headers, frameworks;
    };

    std::string objc_framework_directory() {
        const auto sdk = sdk_root();
        return sdk.empty() ? "" : sdk + "/System/Library/Frameworks";
    }

    namespace {
        struct visitor {
            const clang_api& api;
            objc_environment& environment;
            std::string owner;
            std::exception_ptr error;

            static CXChildVisitResult member(CXCursor cursor, CXCursor, CXClientData data) {
                auto& self = *static_cast<visitor*>(data);
                try {
                    if (cursor.kind == CXCursor_ObjCClassRef && self.owner.empty()) self.owner = self.api.name(cursor);
                    if (self.owner.empty()) return CXChildVisit_Continue;
                    auto& type = self.environment.classes[self.owner];
                    if (cursor.kind == CXCursor_ObjCSuperClassRef) type.base = self.api.name(cursor);
                    if (cursor.kind == CXCursor_ObjCInstanceMethodDecl || cursor.kind == CXCursor_ObjCClassMethodDecl)
                        read_method(self.api, cursor, type);
                    return CXChildVisit_Continue;
                } catch (...) {
                    self.error = std::current_exception();
                    return CXChildVisit_Break;
                }
            }

            static CXChildVisitResult declaration(CXCursor cursor, CXCursor, CXClientData data) {
                auto& self = *static_cast<visitor*>(data);
                try {
                    if (cursor.kind != CXCursor_ObjCInterfaceDecl && cursor.kind != CXCursor_ObjCCategoryDecl)
                        return CXChildVisit_Continue;
                    if (!available(self.api, cursor)) return CXChildVisit_Continue;
                    self.owner.clear();
                    if (cursor.kind == CXCursor_ObjCInterfaceDecl) {
                        self.owner = self.api.name(cursor);
                        if (self.owner.starts_with('_') || !clang_ast::identifier(self.owner)) return CXChildVisit_Continue;
                        self.environment.classes[self.owner].origin = self.api.origin(cursor, "@interface " + self.owner, self.owner);
                    }
                    self.api.visitChildren(cursor, member, data);
                    return self.error ? CXChildVisit_Break : CXChildVisit_Continue;
                } catch (...) {
                    self.error = std::current_exception();
                    return CXChildVisit_Break;
                }
            }

            static void inclusion(CXFile file, CXSourceLocation*, unsigned depth, CXClientData data) {
                auto& self = *static_cast<visitor*>(data);
                if (!depth || self.error) return;
                try {
                    const auto path = self.api.string(self.api.getFileName(file));
                    self.environment.dependencies.insert(path);
                    if (depth == 1) self.environment.direct_headers.insert(path);
                } catch (...) {
                    self.error = std::current_exception();
                }
            }
        };

        std::string framework(const std::string& path) {
            for (const auto& part : fs::path(path)) {
                if (part.extension() == ".framework") return part.stem().string();
            }
            return {};
        }
    }

    std::shared_ptr<objc_environment> read_objc_headers(std::span<const std::string> includes, std::span<const std::string> flags, const language_pack& language) {
        static const auto clang = fs::path(developer_path("/usr/bin/xcrun --find clang"));
        static const auto library = clang.parent_path().parent_path() / "lib/libclang.dylib";
        static auto* handle = clang.is_absolute() ? dlopen(library.c_str(), RTLD_LOCAL | RTLD_NOW) : nullptr;
        const auto sdk = sdk_root();
        if (!handle || sdk.empty()) throw std::runtime_error(language(msg::objc_header_host));
        static const clang_api api{handle};
        auto environment = std::make_shared<objc_environment>();
        for (const auto& header : includes) environment->imports += "#import " + header + "\n";
        std::vector<const char*> args{"-x", "objective-c", "-std=gnu17", "-fobjc-arc", "-fblocks", "-isysroot", sdk.c_str()};
        for (const auto& flag : flags) if (!flag.starts_with("-std=")) args.push_back(flag.c_str());
        std::unique_ptr<void, decltype(api.disposeIndex)> index(api.createIndex(0, 0), api.disposeIndex);
        if (!index) throw std::runtime_error(language(msg::objc_header_host));
        CXUnsavedFile file{"jvav_imports.m", environment->imports.c_str(), environment->imports.size()};
        std::unique_ptr<CXTranslationUnitImpl, decltype(api.disposeTranslationUnit)> unit(
            api.parseTranslationUnit(index.get(), file.Filename, args.data(), static_cast<int>(args.size()), &file, 1, CXTranslationUnit_SkipFunctionBodies),
            api.disposeTranslationUnit);
        if (!unit) throw std::runtime_error(language(msg::objc_header_error, includes.front()));
        for (unsigned i = 0; i < api.getNumDiagnostics(unit.get()); ++i) {
            const auto d = api.getDiagnostic(unit.get(), i);
            const bool failed = api.getDiagnosticSeverity(d) >= CXDiagnostic_Error;
            const auto message = api.string(api.getDiagnosticSpelling(d));
            api.disposeDiagnostic(d);
            if (failed) throw std::runtime_error(language(msg::objc_header_error, message));
        }
        visitor scan{api, *environment};
        api.getInclusions(unit.get(), visitor::inclusion, &scan);
        if (!scan.error) api.visitChildren(api.getTranslationUnitCursor(unit.get()), visitor::declaration, &scan);
        if (scan.error) std::rethrow_exception(scan.error);
        std::erase_if(environment->classes, [](const auto& entry) { return entry.second.origin.path.empty(); });
        for (const auto& path : environment->direct_headers)
            if (auto name = framework(path); !name.empty()) environment->frameworks.insert(std::move(name));
        return environment;
    }

    namespace {
        constexpr auto support = R"jvav(namespace objc

enum objc_error { nil_result, exception }
class _objc_region
class objc_object(private val _objc_owner: _objc_region, internal val _objc_address: void*)
extern "C" unsafe fun jvav_objc_region(address: void*, destroy: (void*, usize) -> void): _objc_region
extern "C" unsafe fun jvav_objc_release(address: void*, length: usize)
private noexcept fun _objc_release(address: void*, length: usize) { unsafe { jvav_objc_release(address, length) } }

)jvav";

        constexpr auto release = R"objc(
#include <stddef.h>
void jvav_objc_release(void *address, size_t length) {
    (void)length;
    @autoreleasepool { (void)(__bridge_transfer id)address; }
}
)objc";

        void append(std::string& list, const std::string& element) {
            if (!list.empty()) list += ", ";
            list += element;
        }

        struct generator {
            const objc_environment& environment;
            bool editor;
            objc_bindings output;
            std::string helpers;
            std::set<std::string> used, active, types;
            std::size_t serial = 0;

            std::string type_name(const value_type& type, const std::string& owner) const {
                if (!type.object) return type.jvav;
                if (type.jvav == "instancetype") return owner;
                return environment.classes.contains(type.jvav) ? type.jvav : "objc_object";
            }

            void emit(const std::string& owner, const std::string& name, const method& m) {
                const auto symbol = "jvav_objc_send_" + std::to_string(serial++);
                const auto result = type_name(m.result, owner);
                const auto storage = m.result.object ? "void*" : result == "bool" ? "uint8" : result;
                std::string signature, params, call, native;
                std::string message = "[" + (m.is_static ? owner : "(__bridge " + owner + " *)receiver");
                if (!m.is_static) {
                    params = "_receiver: void*";
                    call = "this._objc_address";
                    native = "void *receiver";
                }
                if (m.arguments.empty()) message += " " + m.selector;
                for (std::size_t i = 0; i < m.arguments.size(); ++i) {
                    const auto& a = m.arguments[i];
                    const auto id = "a" + std::to_string(i);
                    const auto type = type_name(a.type, owner);
                    if (a.type.object) types.insert(type);
                    append(signature, a.label + ": " + type);
                    append(params, id + ": " + (a.type.object ? "void*" : type));
                    append(call, a.label + (a.type.object ? "._objc_address" : ""));
                    append(native, a.type.native + " " + id);
                    message += " " + a.part + ":" + (a.type.object ? "(__bridge id)" : "") + id;
                }
                message += "]";
                if (result != "void") {
                    append(params, "_out: " + storage + "*");
                    append(call, "&_result");
                    append(native, (result == "bool" ? "unsigned char" : m.result.native) + " *out");
                }
                if (m.result.object) {
                    types.insert(result);
                    if (used.contains(name) && environment.classes.contains(result)) active.insert(result);
                }
                auto& source = output.declarations.source;
                source += m.is_static ? "    static unsafe fun " : "    unsafe fun ";
                output.declarations.origins.emplace(source.size(), m.origin);
                source += name + "(" + signature + ")";
                if (result != "void") source += ": " + result;
                source += " {\n        unsafe {\n";
                if (result != "void") source += "            var _result: " + storage + (m.result.object ? " = null\n" : " = 0\n");
                source += "            if (" + symbol + "(" + call + ") != 0) throw objc_error.exception\n";
                if (m.result.object) {
                    source += "            if (_result == null) throw objc_error.nil_result\n";
                    source += "            return " + result + "(jvav_objc_region(_result, _objc_release), _result)\n";
                } else if (result != "void") source += result == "bool" ? "            return _result != 0\n" : "            return _result\n";
                source += "        }\n    }\n";
                helpers += "extern \"C\" unsafe fun " + symbol + "(" + params + "): int\n";
                if (editor) return;
                // Clang sees the actual selector, including its ARC method family.
                // Retain before draining the per-call pool, even for +0 returns.
                output.adapter += "int " + symbol + "(" + (native.empty() ? "void" : native) + ") {\n    @autoreleasepool {\n        @try {\n            ";
                if (m.result.object) output.adapter += "*out = (__bridge_retained void *)";
                else if (result != "void") output.adapter += result == "bool" ? "*out = !!" : "*out = ";
                output.adapter += message + ";\n            return 0;\n        } @catch (id exception) { (void)exception; return 1; }\n    }\n}\n";
            }

            void define(const std::string& owner, bool complete) {
                const auto& decl = environment.classes.at(owner);
                auto& source = output.declarations.source;
                source += "class ";
                output.declarations.origins.emplace(source.size(), decl.origin);
                source += owner + "(_owner: _objc_region, _address: void*) : objc_object(_owner, _address) {\n";
                if (complete) {
                    if (auto name = framework(decl.origin.path); !name.empty()) output.frameworks.insert(std::move(name));
                    std::map<std::pair<bool, std::string>, const method*> visible;
                    std::set<std::string> bases;
                    for (auto type = &decl; type;) {
                        for (const auto& [key, m] : type->methods) visible.try_emplace(key, &m);
                        const auto base = environment.classes.find(type->base);
                        type = base != environment.classes.end() && bases.insert(type->base).second ? &base->second : nullptr;
                    }
                    std::set<std::string> instances;
                    for (const auto& [_, m] : visible) if (!m->is_static) instances.insert(m->name);
                    for (const auto& [_, m] : visible) {
                        auto name = m->name;
                        if (m->is_static && instances.contains(m->name)) name = "class_" + name;
                        if (name != owner && (editor || used.contains(name))) emit(owner, name, *m);
                    }
                }
                source += "}\n";
            }

            objc_bindings generate(std::span<const std::string_view> sources) {
                output.declarations.dependencies = environment.dependencies;
                output.declarations.direct_headers = environment.direct_headers;
                output.frameworks = environment.frameworks;
                output.declarations.source = support;
                if (!editor) output.adapter = environment.imports + release;
                for (const auto text : sources) {
                    std::visit([&](const auto& tokens) {
                        for (std::size_t i = 0; i < tokens.kinds.size(); ++i) {
                            if (tokens.kinds[i] != token_kind::identifier) continue;
                            const std::string word(text.substr(tokens.starts[i], tokens.lengths[i]));
                            used.insert(word);
                            if (environment.classes.contains(word)) active.insert(word);
                        }
                    }, lex({0, text}));
                }
                std::set<std::string> emitted;
                while (!active.empty()) {
                    auto name = active.extract(active.begin()).value();
                    if (emitted.insert(name).second) define(name, true);
                }
                for (const auto& [name, _] : environment.classes)
                    if (!emitted.contains(name) && (editor || types.contains(name))) define(name, false);
                output.declarations.source += helpers;
                return std::move(output);
            }
        };
    }

    objc_bindings bind_objc_headers(const objc_environment& environment, std::span<const std::string_view> sources, bool editor) {
        return generator{environment, editor}.generate(sources);
    }
#endif
}
