#include <code_generation/managed/cil.h>

#include <algorithm>
#include <array>
#include <boost/uuid/name_generator_sha1.hpp>

namespace mamba::managed {
    namespace {
        using cil::bytes;
        using enum type_symbol;
        constexpr std::size_t section_rva = 0x2000;
        constexpr std::size_t cli_header_size = 72;

        std::uint8_t element(type_symbol type) {
            if (is_enum_type(type)) type = integer;
            switch (type) {
                case void_type: return 0x01;
                case boolean:   return 0x02;
                case integer:   return 0x08;
                case real:      return 0x0d;
                case string:    return 0x0e;
                default: throw std::logic_error("invalid CIL type");
            }
        }

        bytes signature(type_symbol result, std::span<const type_symbol> parameters) {
            bytes sig;
            sig.u1(0); // default, static
            cil::compressed(sig, parameters.size());
            sig.u1(element(result));
            for (const auto type : parameters) sig.u1(element(type));
            return sig;
        }

        // ECMA-335 II.22. Each table has a fixed row layout. Heap indices
        // are always four bytes, table indices and coded indices two bytes.
        struct metadata {
            bytes strings, user_strings, blobs;
            bytes fields, methods, locals;
            std::size_t local_signatures = 0;

            metadata() {
                strings.u1(0);
                user_strings.u1(0);
                blobs.u1(0);
            }

            std::size_t text(std::string_view name) {
                const auto index = strings.size();
                strings.append(name);
                strings.u1(0);
                return index;
            }

            std::size_t blob(std::string_view data) {
                const auto index = blobs.size();
                cil::compressed(blobs, data.size());
                blobs.append(data);
                return index;
            }

            void declare_field(std::size_t index, type_symbol type) {
                bytes sig;
                sig.u1(6); // FIELD
                sig.u1(element(type));
                fields.u2(0x11); // private static
                fields.u4(text("$field" + std::to_string(index)));
                fields.u4(blob(sig.bytes));
            }

            std::size_t local_token(const method& body) {
                if (body.locals.empty()) return 0;
                bytes sig;
                sig.u1(7); // LOCAL_SIG
                cil::compressed(sig, body.locals.size());
                for (const auto type : body.locals) sig.u1(element(type));
                locals.u4(blob(sig.bytes));
                return 0x11000000 | ++local_signatures;
            }

            void write_method(bytes& section, const method& body) {
                require_size(body.parameters.size() <= UINT16_MAX && body.locals.size() <= UINT16_MAX);
                section.align(4);
                const auto init = body.kind == method_kind::type_initializer;
                require_size(body.name.size() <= 1023);
                methods.u4(section_rva + section.size());
                methods.u2(0); // managed IL
                methods.u2(init ? 0x1891 : body.kind == method_kind::function ? 0x0096 : 0x0091);
                methods.u4(text(init ? ".cctor" : body.name));
                methods.u4(blob(signature(body.result, body.parameters).bytes));
                methods.u2(1); // no optional Param rows

                const auto instructions = cil::encode(body, user_strings);
                section.u2(0x3013); // fat header, three words, init locals
                section.u2(body.max_stack);
                section.u4(instructions.size());
                section.u4(local_token(body));
                section.append(instructions.bytes);
            }

            void type_def(bytes& rows, std::size_t flags, std::string_view name, std::size_t base) {
                rows.u4(flags);
                rows.u4(text(name));
                rows.u4(0); // global namespace
                rows.u2(base);
                rows.u2(1); // FieldList
                rows.u2(1); // MethodList
            }

            void string_member(bytes& rows, std::string_view name, type_symbol result) {
                constexpr std::array parameters{ string, string };
                rows.u2((2 << 3) | 1); // MemberRefParent: TypeRef 2, System.String
                rows.u4(text(name));
                rows.u4(blob(signature(result, parameters).bytes));
            }

            bytes tables(const module& program) {
                bytes rows;
                rows.u4(0);
                rows.u1(2); rows.u1(0);
                rows.u1(7); rows.u1(1);
                // Module, TypeRef, TypeDef, Field, MethodDef, MemberRef,
                // StandAloneSig, Assembly and AssemblyRef in table-number order.
                rows.u8(0x0000000900020457ULL);
                rows.u8(0); // no sort order promised
                rows.u4(1); rows.u4(3); rows.u4(2);
                rows.u4(program.fields.size());
                rows.u4(program.methods.size());
                rows.u4(4); rows.u4(local_signatures);
                rows.u4(1); rows.u4(1);

                rows.u2(0);
                rows.u4(text(program.name + ".dll"));
                rows.u4(1); // MVID
                rows.u4(0); rows.u4(0);
                const auto system = text("System");
                for (const auto name : { "Object", "String" }) {
                    rows.u2((1 << 2) | 2); // ResolutionScope: AssemblyRef 1
                    rows.u4(text(name));
                    rows.u4(system);
                }
                rows.u2((1 << 2) | 2); // TypeRef 3, System.Threading.Thread
                rows.u4(text("Thread"));
                rows.u4(text("System.Threading"));
                type_def(rows, 0, "<Module>", 0);
                type_def(rows, 0x181, program.name, (1 << 2) | 1); // public abstract sealed, extends Object
                rows.append(fields.bytes);
                rows.append(methods.bytes);
                string_member(rows, "Concat", string);
                string_member(rows, "op_Equality", boolean);
                string_member(rows, "op_Inequality", boolean);
                rows.u2((3 << 3) | 1); // MemberRefParent: TypeRef 3
                rows.u4(text("MemoryBarrier"));
                rows.u4(blob(signature(void_type, {}).bytes));
                rows.append(locals.bytes);

                rows.u4(0x8004); // Assembly.HashAlgId
                rows.u8(1); // version 1.0.0.0
                rows.u4(0); rows.u4(0);
                rows.u4(text(program.name));
                rows.u4(0);
                rows.u8(4); // mscorlib 4.0.0.0
                rows.u4(0);
                rows.u4(blob("\xb7\x7a\x5c\x56\x19\x34\xe0\x89"));
                rows.u4(text("mscorlib"));
                rows.u4(0); rows.u4(0);
                return rows;
            }

            bytes root(const module& program, const bytes& section) {
                auto table_data = tables(program);
                bytes result;
                result.u4(0x424a5342); // BSJB
                result.u2(1); result.u2(1);
                result.u4(0);
                result.u4(12);
                result.append("v4.0.30319");
                result.zeros(2);
                result.u2(0);
                result.u2(5);

                bytes guid;
                guid.zeros(16);
                struct stream { std::string_view name; bytes& data; };
                const stream streams[] = { {"#~", table_data}, {"#Strings", strings}, {"#US", user_strings}, {"#GUID", guid}, {"#Blob", blobs} };
                std::size_t offset = result.size();
                for (const auto& [name, data] : streams) offset += 8 + (name.size() / 4 + 1) * 4;
                std::size_t guid_offset = 0;
                for (const auto& [name, data] : streams) {
                    if (name == "#GUID") guid_offset = offset;
                    data.align(4);
                    result.u4(offset);
                    result.u4(data.size());
                    result.append(name);
                    result.u1(0);
                    result.align(4);
                    offset += data.size();
                }
                for (const auto& entry : streams) result.append(entry.data.bytes);

                // Derive a repeatable module ID from both the IL and the metadata.
                const boost::uuids::name_generator_sha1 hash_code(boost::uuids::uuid{});
                const boost::uuids::name_generator_sha1 hash_metadata(hash_code(section.bytes));
                auto id = hash_metadata(result.bytes);
                // The first three fields of a CLI GUID are little endian.
                std::reverse(id.begin(), id.begin() + 4);
                std::reverse(id.begin() + 4, id.begin() + 6);
                std::reverse(id.begin() + 6, id.begin() + 8);
                result.bytes.replace(guid_offset, 16, reinterpret_cast<const char*>(id.data()), 16);
                return result;
            }
        };

        // PE32 IL-only library. The CLR directory locates the CLI header at
        // the start of .text. There is no native entry point or machine code.
        std::string portable_executable(bytes& section) {
            constexpr std::size_t file_alignment = 512;
            const auto virtual_size = section.size();
            section.align(file_alignment);
            bytes pe;
            pe.append("MZ");
            pe.zeros(58);
            pe.u4(64);
            pe.u4(0x4550); // PE\0\0
            pe.u2(0x14c); // I386 + ILONLY, no 32BITREQUIRED
            pe.u2(1);
            pe.zeros(12);
            pe.u2(224);
            pe.u2(0x2102); // executable image, 32-bit format, DLL

            pe.u2(0x10b);
            pe.u2(0);
            pe.u4(section.size());
            pe.zeros(12); // initialized data, uninitialized data, entry point
            pe.u4(section_rva);
            pe.u4(0);
            pe.u4(0x400000);
            pe.u4(section_rva);
            pe.u4(file_alignment);
            pe.u4(4); pe.u4(0); pe.u4(4);
            pe.u4(0);
            pe.u4(section_rva + (virtual_size + section_rva - 1) / section_rva * section_rva);
            pe.u4(file_alignment);
            pe.u4(0);
            pe.u2(3); // console subsystem
            pe.u2(0x8500);
            pe.u4(0x100000); pe.u4(0x1000);
            pe.u4(0x100000); pe.u4(0x1000);
            pe.u4(0);
            pe.u4(16);
            pe.zeros(14 * 8);
            pe.u4(section_rva);
            pe.u4(cli_header_size);
            pe.zeros(8);

            pe.append(".text");
            pe.zeros(3);
            pe.u4(virtual_size);
            pe.u4(section_rva);
            pe.u4(section.size());
            pe.u4(file_alignment);
            pe.zeros(12);
            pe.u4(0x60000020); // code, execute, read
            pe.align(file_alignment);
            pe.append(section.bytes);
            return std::move(pe.bytes);
        }
    } // namespace

    std::string assembly(const module& program) {
        require_size(program.methods.size() < UINT16_MAX && program.fields.size() < UINT16_MAX);
        metadata info;
        bytes section;
        section.u4(cli_header_size);
        section.u2(2); section.u2(5);
        section.zeros(8); // metadata directory filled after encoding the methods
        section.u4(1); // ILONLY
        section.zeros(cli_header_size - section.size());
        for (std::size_t i = 0; i < program.fields.size(); ++i) info.declare_field(i, program.fields[i]);
        for (const auto& body : program.methods) info.write_method(section, body);
        section.align(4);
        const auto root = info.root(program, section);
        require_size(section.size() + root.size() <= UINT32_MAX - section_rva);
        section.patch_u4(8, section_rva + section.size());
        section.patch_u4(12, root.size());
        section.append(root.bytes);
        return portable_executable(section);
    }
} // namespace mamba::managed
