#include <code_generation/machine/object.h>
#include <code_generation/native_libraries.h>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace mamba::machine {
    namespace {
        using offset = std::uint64_t;

        offset aligned(offset position, unsigned alignment) {
            return (position + alignment - 1) & ~offset(alignment - 1);
        }

        // Write the file layout explicitly, independent of host byte order,
        // structure padding and the availability of any target SDK.
        struct bytes {
            std::string data;

            void integer(offset value, unsigned width) {
                for (unsigned i = 0; i < width; ++i) {
                    data.push_back(static_cast<char>(value & 0xff));
                    value >>= 8;
                }
                if (value) throw std::invalid_argument("object field exceeds its encoded width");
            }

            void u1(offset value) { integer(value, 1); }
            void u2(offset value) { integer(value, 2); }
            void u4(offset value) { integer(value, 4); }
            void u8(offset value) { integer(value, 8); }

            void zeros(offset count) { data.append(count, '\0'); }
            void align(unsigned alignment) { zeros(aligned(data.size(), alignment) - data.size()); }

            void fixed(std::string_view name, unsigned width) {
                if (name.size() > width) throw std::invalid_argument("object name exceeds its field");
                data.append(name);
                zeros(width - name.size());
            }

            offset string(std::string_view name) {
                const auto start = data.size();
                data.append(name);
                u1(0);
                return start;
            }
        };

        // All three formats reserve section 0 for undefined symbols.
        constexpr offset text_section = 1;
        constexpr offset first_data_section = text_section + 1;

        struct symbol {
            std::string_view name;
            offset section;
            offset address; // Relative to the defining section.
            offset size;

            bool is_data() const { return section >= first_data_section; }
        };

        struct data_section {
            bool writable;
            unsigned alignment = 1;
            offset address = 0; // Relative to the beginning of the text section.
            offset size = 0;
            std::vector<std::pair<offset, std::string_view>> contents{};

            offset append(const data_image& item) {
                if (item.bytes.empty()) throw std::invalid_argument("empty data in object");
                if (!std::has_single_bit(item.alignment)) throw std::invalid_argument("invalid object data alignment");
                alignment = std::max(alignment, item.alignment);
                const auto start = aligned(size, item.alignment);
                contents.emplace_back(start, item.bytes);
                size = start + item.bytes.size();
                return start;
            }
        };

        struct reference {
            offset address;
            offset index;
            unsigned type;
            bool pc_relative;
        };

        struct initializer_section {
            reference target;
            offset address = 0; // Relative to the beginning of the text section.
        };

        void check_name(std::string_view name) {
            if (name.empty() || name.contains('\0')) throw std::invalid_argument("invalid object symbol name");
        }

        // Keep code in source order. Symbol indices group local definitions,
        // exported definitions and then imports, as required by LC_DYSYMTAB.
        struct layout {
            std::span<const function_image> functions;
            std::vector<data_section> data_sections;
            std::vector<symbol> symbols;
            std::vector<reference> references;
            std::optional<initializer_section> initializer;
            offset definition_count;
            offset local_count;
            offset text_size = 0;

            layout(std::span<const function_image> input, std::span<const data_image> data) :
                functions(input), symbols(input.size() + data.size()), definition_count(symbols.size()),
                local_count(data.size() + static_cast<offset>(std::ranges::count(input, false, &function_image::exported))) {
                if (input.empty()) throw std::invalid_argument("object has no functions");
                std::map<std::string_view, offset> indices;
                offset local = 0, external = local_count;
                for (const auto& function : functions) {
                    check_name(function.name);
                    if (function.bytes.empty()) throw std::invalid_argument("empty function in object");
                    const auto index = function.exported ? external++ : local++;
                    if (!indices.emplace(function.name, index).second) throw std::invalid_argument("duplicate function in object");
                    symbols[index] = { function.name, text_section, text_size, function.bytes.size() };
                    text_size = aligned(text_size + function.bytes.size(), 4);
                    if (function.initializer_relocation) {
                        if (function.exported) throw std::invalid_argument("object initializer must be local");
                        if (initializer) throw std::invalid_argument("multiple initializers in object");
                        initializer = initializer_section{ { 0, index, *function.initializer_relocation, false } };
                    }
                }

                for (bool writable : { false, true }) {
                    data_section section{ .writable = writable };
                    const auto number = first_data_section + data_sections.size();
                    for (const auto& item : data) {
                        if (item.writable != writable) continue;
                        check_name(item.name);
                        if (!indices.emplace(item.name, local).second) throw std::invalid_argument("duplicate object symbol");
                        symbols[local++] = { item.name, number, section.append(item), item.bytes.size() };
                    }
                    if (section.size) data_sections.push_back(std::move(section));
                }

                // Resolve every definition before assigning indices to imports.
                for (const auto& function : functions) {
                    const auto base = symbols[indices.at(function.name)].address;
                    for (const auto& field : function.relocations) {
                        check_name(field.symbol);
                        if (field.offset % 4 || offset(field.offset) + 4 > function.bytes.size()) {
                            throw std::invalid_argument("invalid relocation offset");
                        }
                        const auto [it, added] = indices.try_emplace(field.symbol, symbols.size());
                        if (added) symbols.push_back({ field.symbol, 0, 0, 0 });
                        references.push_back({ base + field.offset, it->second, field.type, field.pc_relative });
                    }
                }
                std::ranges::sort(references, {}, &reference::address);
                if (std::ranges::adjacent_find(references, {}, &reference::address) != references.end()) {
                    throw std::invalid_argument("multiple relocations for one field");
                }
            }

            offset section_count() const {
                return 1 + data_sections.size() + initializer.has_value();
            }

            // Mach-O aligns segment addresses from zero. ELF and COFF can
            // align the raw section data from the file offset of the code.
            offset place_sections(offset text_start) {
                auto end = text_start + text_size;
                for (auto& section : data_sections) {
                    const auto start = aligned(end, section.alignment);
                    section.address = start - text_start;
                    end = start + section.size;
                }
                if (initializer) {
                    const auto start = aligned(end, 8);
                    initializer->address = start - text_start;
                    end = start + 8;
                }
                return end;
            }

            void write_sections(bytes& file) const {
                const auto text_start = file.data.size();
                for (const auto& function : functions) {
                    file.data.append(function.bytes);
                    file.align(4);
                }
                for (const auto& section : data_sections) {
                    for (const auto& [position, contents] : section.contents) {
                        file.zeros(text_start + section.address + position - file.data.size());
                        file.data.append(contents);
                    }
                }
                if (initializer) {
                    file.zeros(text_start + initializer->address - file.data.size());
                    file.u8(0); // The linker supplies the function address.
                }
            }
        };

        std::string macho(unsigned cpu, layout& image, std::span<const std::string> libraries) {
            bytes options;
            for (const auto& library : libraries) {
                const auto arguments = codegen::macho_linker_arguments(library);
                offset size = 12;
                for (const auto& arg : arguments) size += arg.size() + 1;
                options.u4(0x2d); // LC_LINKER_OPTION
                options.u4(aligned(size, 8));
                options.u4(arguments.size());
                for (const auto& arg : arguments) options.string(arg);
                options.align(8);
            }
            const auto section_count = image.section_count();
            const auto segment_command_size = 72 + 80 * section_count;
            const auto command_size = segment_command_size + 24 + 24 + 80 + options.data.size();
            const auto text_start = 32 + command_size;
            const auto segment_size = image.place_sections(0);
            const auto reloc_start = aligned(text_start + segment_size, 8);
            const auto init_reloc_start = reloc_start + 8 * image.references.size();
            const auto symbol_start = init_reloc_start + (image.initializer ? 8 : 0);
            const auto string_start = symbol_start + 16 * image.symbols.size();

            bytes strings, symbols;
            strings.u1(0);
            for (offset i = 0; i < image.symbols.size(); ++i) {
                const auto& item = image.symbols[i];
                const auto base = item.is_data() ? image.data_sections[item.section - first_data_section].address : 0;
                symbols.u4(strings.data.size());
                strings.u1('_');
                strings.string(item.name);
                symbols.u1((item.section ? 0x0e : 0) | (i < image.local_count ? 0 : 1)); // N_SECT, N_EXT
                symbols.u1(item.section);
                symbols.u2(0);
                symbols.u8(base + item.address);
            }
            strings.align(8);

            bytes file;
            file.u4(0xfeedfacf); // MH_MAGIC_64
            file.u4(cpu);
            file.u4(cpu == 0x01000007 ? 3 : 0); // CPU_SUBTYPE_X86_64_ALL is 3.
            file.u4(1); // MH_OBJECT
            file.u4(4 + libraries.size());
            file.u4(command_size);
            file.u4(0x2000); // MH_SUBSECTIONS_VIA_SYMBOLS
            file.u4(0);

            file.u4(0x19); // LC_SEGMENT_64
            file.u4(segment_command_size);
            file.zeros(16);
            file.u8(0);
            file.u8(segment_size);
            file.u8(text_start);
            file.u8(segment_size);
            file.u4(7); file.u4(7);
            file.u4(section_count); file.u4(0);
            auto section_header = [&](std::string_view name, std::string_view segment, offset address, offset size, unsigned alignment, offset relocation_offset, offset relocations, unsigned flags) {
                file.fixed(name, 16);
                file.fixed(segment, 16);
                file.u8(address);
                file.u8(size);
                file.u4(text_start + address);
                file.u4(static_cast<unsigned>(std::countr_zero(alignment)));
                file.u4(relocations ? relocation_offset : 0);
                file.u4(relocations);
                file.u4(flags);
                file.zeros(12);
            };
            section_header("__text", "__TEXT", 0, image.text_size, 4, reloc_start, image.references.size(), 0x80000400);
            for (const auto& section : image.data_sections) {
                section_header(section.writable ? "__data" : "__const", section.writable ? "__DATA" : "__TEXT", section.address, section.size, section.alignment, 0, 0, 0);
            }
            if (image.initializer) {
                section_header("__mod_init_func", "__DATA", image.initializer->address, 8, 8, init_reloc_start, 1, 9); // S_MOD_INIT_FUNC_POINTERS
            }

            file.u4(0x32); // LC_BUILD_VERSION
            file.u4(24);
            file.u4(1); // macOS
            file.u4(11 << 16);
            file.zeros(8);

            file.u4(2); // LC_SYMTAB
            file.u4(24);
            file.u4(symbol_start);
            file.u4(image.symbols.size());
            file.u4(string_start);
            file.u4(strings.data.size());

            file.u4(0xb); // LC_DYSYMTAB
            file.u4(80);
            file.u4(0);
            file.u4(image.local_count);
            file.u4(image.local_count);
            file.u4(image.definition_count - image.local_count);
            file.u4(image.definition_count);
            file.u4(image.symbols.size() - image.definition_count);
            file.zeros(48);
            file.data.append(options.data);

            image.write_sections(file);
            file.align(8);
            // Mach-O orders relocations by decreasing section offset.
            // Even a local definition is referenced by its symbol table index.
            auto write_relocation = [&](const reference& field, unsigned log_size) {
                if (field.address > INT32_MAX || field.index > 0xffffff || field.type > 15) {
                    throw std::invalid_argument("Mach-O relocation exceeds its encoded width");
                }
                file.u4(field.address);
                file.u4(field.index | (unsigned(field.pc_relative) << 24) | (log_size << 25) | (1u << 27) | (field.type << 28));
            };
            for (auto it = image.references.rbegin(); it != image.references.rend(); ++it) write_relocation(*it, 2);
            if (image.initializer) write_relocation(image.initializer->target, 3);
            file.data.append(symbols.data);
            file.data.append(strings.data);
            return std::move(file.data);
        }

        std::string elf(unsigned machine, layout& image, std::span<const std::string> libraries) {
            bytes dependencies;
            for (const auto& library : libraries) dependencies.string(library);
            const auto rela = 1 + image.section_count(); // Section zero precedes the loadable sections.
            const auto symtab = rela + 1 + image.initializer.has_value();
            const auto strtab = symtab + 1;
            const auto section_count = strtab + 2 + !libraries.empty();

            // One string table serves both section and symbol names.
            bytes strings, symbols;
            strings.u1(0);
            symbols.zeros(24); // STN_UNDEF
            if (machine == 183) {
                // AAELF64 mapping symbols distinguish instruction and data ranges.
                for (offset section = text_section; section < rela; ++section) {
                    symbols.u4(strings.string(section == text_section ? "$x" : "$d"));
                    symbols.u1(0); symbols.u1(0);
                    symbols.u2(section);
                    symbols.zeros(16);
                }
            }
            const auto first_symbol = symbols.data.size() / 24;
            for (offset i = 0; i < image.symbols.size(); ++i) {
                const auto& item = image.symbols[i];
                symbols.u4(strings.string(item.name));
                const unsigned type = item.is_data() ? 1 : 2; // STT_OBJECT or STT_FUNC
                symbols.u1(type | (i < image.local_count ? 0 : 0x10));
                symbols.u1(0);
                symbols.u2(item.section);
                symbols.u8(item.address);
                symbols.u8(item.size);
            }

            constexpr offset text_start = 64;
            const auto reloc_start = aligned(image.place_sections(text_start), 8);
            const auto init_reloc_start = reloc_start + 24 * image.references.size();
            const auto symbol_start = init_reloc_start + (image.initializer ? 24 : 0);
            const auto string_start = symbol_start + symbols.data.size();
            bytes sections;
            sections.zeros(64); // SHT_NULL
            auto section_header = [&](offset name, unsigned type, unsigned flags, offset start, offset size, offset link, offset info, unsigned alignment, unsigned entry_size) {
                sections.u4(name);
                sections.u4(type);
                sections.u8(flags);
                sections.u8(0);
                sections.u8(start);
                sections.u8(size);
                sections.u4(link);
                sections.u4(info);
                sections.u8(alignment);
                sections.u8(entry_size);
            };
            section_header(strings.string(".text"), 1, 6, text_start, image.text_size, 0, 0, 4, 0);
            for (const auto& section : image.data_sections) {
                const auto name = strings.string(section.writable ? ".data" : ".rodata");
                section_header(name, 1, section.writable ? 3 : 2, text_start + section.address, section.size, 0, 0, section.alignment, 0);
            }
            if (image.initializer) {
                section_header(strings.string(".init_array"), 14, 3, text_start + image.initializer->address, 8, 0, 0, 8, 8);
            }
            section_header(strings.string(".rela.text"), 4, 0x40, reloc_start, init_reloc_start - reloc_start, symtab, text_section, 8, 24);
            if (image.initializer) {
                const auto init_array = first_data_section + image.data_sections.size();
                section_header(strings.string(".rela.init_array"), 4, 0x40, init_reloc_start, 24, symtab, init_array, 8, 24);
            }
            section_header(strings.string(".symtab"), 2, 0, symbol_start, symbols.data.size(), strtab, first_symbol + image.local_count, 8, 24);
            const auto names = strings.string(".strtab");
            const auto non_executable_stack = strings.string(".note.GNU-stack");
            const auto deplibs = libraries.empty() ? 0 : strings.string(".deplibs");
            section_header(names, 3, 0, string_start, strings.data.size(), 0, 0, 1, 0);
            section_header(non_executable_stack, 1, 0, string_start, 0, 0, 0, 1, 0);
            if (deplibs) {
                // SHT_LLVM_DEPENDENT_LIBRARIES contains NUL-terminated names.
                section_header(deplibs, 0x6fff4c04, 0, string_start + strings.data.size(), dependencies.data.size(), 0, 0, 1, 0);
            }

            bytes file;
            file.fixed("\177ELF\2\1\1", 16); // ELFCLASS64, ELFDATA2LSB, EV_CURRENT
            file.u2(1); // ET_REL
            file.u2(machine);
            file.u4(1);
            file.zeros(16);
            file.u8(aligned(string_start + strings.data.size() + dependencies.data.size(), 8));
            file.u4(0);
            file.u2(64);
            file.u2(0); file.u2(0);
            file.u2(64);
            file.u2(section_count);
            file.u2(strtab);

            image.write_sections(file);
            file.align(8);
            auto write_relocation = [&](const reference& field) {
                file.u8(field.address);
                file.u4(field.type);
                file.u4(first_symbol + field.index);
                file.u8(0); // Elf64_Rela.r_addend
            };
            for (const auto& field : image.references) write_relocation(field);
            if (image.initializer) write_relocation(image.initializer->target);
            file.data.append(symbols.data);
            file.data.append(strings.data);
            file.data.append(dependencies.data);
            file.align(8);
            file.data.append(sections.data);
            return std::move(file.data);
        }

        std::string coff(unsigned machine, layout& image, std::span<const std::string> libraries) {
            std::string directives;
            for (const auto& library : libraries) directives += " " + codegen::coff_library_option(library);
            const auto section_count = image.section_count() + !directives.empty();
            const auto text_start = 20 + 40 * section_count;
            const auto reloc_start = image.place_sections(text_start);
            const auto count = image.references.size();
            const bool overflow = count >= UINT16_MAX;
            const auto init_reloc_start = reloc_start + 10 * (count + overflow);
            const auto directive_start = init_reloc_start + (image.initializer ? 10 : 0);
            const auto symbol_start = directive_start + directives.size();

            bytes file;
            file.u2(machine);
            file.u2(section_count);
            file.u4(0); // deterministic timestamp
            file.u4(symbol_start);
            file.u4(image.symbols.size());
            file.zeros(4);

            auto section_header = [&](std::string_view name, offset address, offset size, unsigned alignment, offset relocation_offset, offset relocations, unsigned flags) {
                if (alignment > 8192) throw std::invalid_argument("COFF section alignment exceeds 8192 bytes");
                const auto alignment_bits = static_cast<unsigned>(std::bit_width(alignment)) << 20;
                file.fixed(name, 8);
                file.zeros(8);
                file.u4(size);
                file.u4(text_start + address);
                file.u4(relocations ? relocation_offset : 0);
                file.u4(0);
                file.u2(std::min<offset>(relocations, UINT16_MAX));
                file.u2(0);
                file.u4(flags | alignment_bits);
            };
            section_header(".text", 0, image.text_size, 4, reloc_start, count, 0x60000020 | (overflow ? 0x01000000 : 0));
            for (const auto& section : image.data_sections) {
                section_header(section.writable ? ".data" : ".rdata", section.address, section.size, section.alignment, 0, 0, section.writable ? 0xc0000040 : 0x40000040);
            }
            if (image.initializer) {
                section_header(".CRT$XCU", image.initializer->address, 8, 8, init_reloc_start, 1, 0x40000040);
            }
            if (!directives.empty())
                section_header(".drectve", directive_start - text_start, directives.size(), 1, 0, 0, 0x00000a00);

            image.write_sections(file);
            if (overflow) {
                // IMAGE_SCN_LNK_NRELOC_OVFL counts the extra record itself.
                file.u4(count + 1);
                file.zeros(6);
            }
            auto write_relocation = [&](const reference& field) {
                file.u4(field.address);
                file.u4(field.index);
                file.u2(field.type);
            };
            for (const auto& field : image.references) write_relocation(field);
            if (image.initializer) write_relocation(image.initializer->target);
            file.data.append(directives);

            bytes strings;
            for (offset i = 0; i < image.symbols.size(); ++i) {
                const auto& item = image.symbols[i];
                if (item.name.size() <= 8) {
                    file.fixed(item.name, 8);
                } else {
                    file.u4(0);
                    file.u4(4 + strings.string(item.name));
                }
                file.u4(item.address);
                file.u2(item.section);
                file.u2(item.is_data() ? 0 : 0x20); // data or function
                file.u1(i < image.local_count ? 3 : 2); // static or external
                file.u1(0);
            }
            file.u4(4 + strings.data.size());
            file.data.append(strings.data);
            return std::move(file.data);
        }
    }

    std::string write_object(object_format format, unsigned machine_id, std::span<const function_image> functions, std::span<const data_image> data) {
        return write_object(format, machine_id, functions, data, {});
    }

    std::string write_object(object_format format, unsigned machine_id, std::span<const function_image> functions,
        std::span<const data_image> data, std::span<const std::string> libraries) {
        if (!machine_id) throw std::invalid_argument("missing object machine identifier");
        layout image(functions, data);
        switch (format) {
            case object_format::macho: return macho(machine_id, image, libraries);
            case object_format::elf: return elf(machine_id, image, libraries);
            case object_format::coff: return coff(machine_id, image, libraries);
        }
        throw std::invalid_argument("unknown object format");
    }
}
