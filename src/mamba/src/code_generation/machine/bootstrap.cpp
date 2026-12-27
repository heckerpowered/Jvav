#include <code_generation/machine.h>
#include <code_generation/machine/program.h>

#include "runtime.h"

#include <algorithm>
#include <charconv>
#include <map>
#include <set>
#include <stdexcept>
#include <string_view>

namespace mamba::machine {
    namespace {
        using text = std::string_view;

        [[noreturn]] void invalid(text what) {
            throw std::invalid_argument("invalid machine assembly: " + std::string(what));
        }

        std::uint64_t number(text word, int base = 10) {
            const bool negative = word.starts_with('-');
            if (negative) word.remove_prefix(1);
            std::uint64_t value;
            auto [end, error] = std::from_chars(word.data(), word.data() + word.size(), value, base);
            if (error != std::errc{} || end != word.data() + word.size()) invalid(word);
            return negative ? -value : value;
        }

        // A word assembly program uses named, mutable frame slots. Instructions
        // read their operands before overwriting a destination. No value lives
        // in a scratch register across instructions, calls or branch edges.
        struct instruction {
            text line;
            std::vector<text> words;
            explicit instruction(text line) : line(line) {
                while (!line.empty()) {
                    auto word = line.substr(0, line.find_first_of(" \t"));
                    if (word.starts_with(';')) break;
                    if (!word.empty()) words.push_back(word);
                    line.remove_prefix(std::min(line.size(), word.size() + 1));
                }
            }
            text operator[](std::size_t i) const {
                if (i >= words.size()) invalid(line);
                return words[i];
            }
            unsigned arg(std::size_t i, unsigned fallback) const {
                if (i >= words.size()) return fallback;
                auto value = number(words[i]);
                if (value > UINT32_MAX) invalid(line);
                return static_cast<unsigned>(value);
            }
        };

        // Hook expansion evaluates Jvav. Cache identical expansions per
        // module, especially the frequent loads and stores of the same slots.
        class assembler {
            encoder output;
            using key = std::pair<std::string, std::vector<std::uint64_t>>;
            std::map<key, std::string> expansions;
        public:
            unsigned page, offset, call, initializer, cpu;
            object_format format;
            assembler(const program& code, const target& machine, const language_pack& language)
                : output(code, machine, language), page(output.property("page_relocation")),
                  offset(output.property("offset_relocation")), call(output.property("call_relocation")),
                  initializer(output.property("initializer_relocation")), cpu(output.property("machine_id")),
                  format(static_cast<object_format>(output.property("object_format"))) {}

            const std::string& encode(text hook, std::initializer_list<std::uint64_t> args) {
                auto [it, fresh] = expansions.try_emplace(key{ std::string(hook), args });
                if (fresh) {
                    output.member(hook, args);
                    it->second = output.take();
                }
                return it->second;
            }
        };

        class procedure {
            assembler& target;
            function_image image;
            std::map<text, unsigned> slots;
            unsigned bytes = 0;
            struct fixup { unsigned pc; text label; bool conditional; };
            std::vector<fixup> jumps;
            std::map<text, unsigned> labels;

            unsigned pc() const { return static_cast<unsigned>(image.bytes.size()); }
            void emit(text hook, std::initializer_list<std::uint64_t> args = {}) {
                image.bytes += target.encode(hook, args);
            }
            void load(unsigned reg, unsigned base, unsigned offset, unsigned bits = 64) {
                emit("load_scalar", {reg, base, offset, std::max(8u, bits), 0});
            }
            void store(unsigned reg, unsigned base, unsigned offset, unsigned bits = 64) {
                emit("store_scalar", {reg, base, offset, std::max(8u, bits), 0});
            }
            void literal(unsigned reg, std::uint64_t value) {
                emit("literal_word", {reg, static_cast<unsigned>(value), value >> 32});
            }
            void address(unsigned reg, text symbol) {
                image.relocations.push_back({pc(), std::string(symbol), target.page});
                emit("address_page", {reg});
                image.relocations.push_back({pc(), std::string(symbol), target.offset, false});
                emit("address_offset", {reg});
            }
            void invoke(text symbol) {
                image.relocations.push_back({pc(), std::string(symbol), target.call});
                emit("invoke");
            }
            unsigned reserve(unsigned count) {
                if (!count || count > 32768 - bytes) invalid("frame exceeds 32 KiB");
                auto first = bytes;
                bytes += (count + 7) & ~7u;
                return first;
            }
            void assign(text dest, unsigned reg) {
                if (dest == "_") return;
                auto [slot, fresh] = slots.try_emplace(dest);
                if (fresh) slot->second = reserve(8);
                store(reg, 31, slot->second);
            }
            void value(unsigned reg, text operand) {
                if (operand.starts_with('@')) address(reg, operand.substr(1));
                else if (operand.starts_with('-') || (operand.front() >= '0' && operand.front() <= '9'))
                    literal(reg, number(operand));
                else if (auto it = slots.find(operand); it != slots.end()) load(reg, 31, it->second);
                else invalid("unknown slot " + std::string(operand) + " in " + image.name);
            }

            // Extra words and Darwin variadic arguments start at SP. Keep
            // this area separate from the slots live across the call.
            static unsigned registers(const instruction& line) {
                const auto count = line[0] == "varcall" ? line.arg(2, 0) : 8;
                if (count > 8) invalid(line.line);
                return count;
            }
            static unsigned first_argument(const instruction& line) {
                return line[0] == "varcall" ? 4 : 3;
            }

            void call(const instruction& line) {
                const auto first = first_argument(line);
                const auto symbol = line[first - 1];
                const auto fixed = registers(line);
                for (unsigned i = first; i < line.words.size(); ++i) {
                    auto reg = i - first;
                    if (reg < fixed) value(reg, line[i]);
                    else {
                        value(9, line[i]);
                        store(9, 31, (reg - fixed) * 8);
                    }
                }
                invoke(symbol);
                assign(line[1], 0);
            }

            void lower(const instruction& line) {
                auto op = line[0];
                if (op == "call" || op == "varcall") return call(line);
                if (op == "syscall") {
                    if (line.words.size() != 6 && line.words.size() != 9) invalid(line.line);
                    value(16, line[2]);
                    for (unsigned i = 3; i < line.words.size(); ++i) value(i - 3, line[i]);
                    emit("darwin_syscall");
                    return assign(line[1], 0);
                }
                if (op == "label") {
                    if (!labels.emplace(line[1], pc()).second) invalid(line.line);
                    return;
                }
                if (op == "jump" || op == "zero") {
                    const bool test = op == "zero";
                    if (test) value(9, line[1]);
                    jumps.push_back({pc(), line[test ? 2 : 1], test});
                    if (test) emit("jump_if_zero", {9, 0});
                    else emit("jump", {0});
                    return;
                }
                if (op == "trap") return emit("trap");
                if (op == "return") {
                    if (line.words.size() > 1) value(0, line[1]);
                    return emit("end_frame");
                }
                if (op == "store") {
                    value(10, line[1]);
                    value(9, line[2]);
                    return store(9, 10, line.arg(3, 0), line.arg(4, 64));
                }
                if (op == "stack") emit("stack_address", {9, reserve(line.arg(2, 0))});
                else if (op == "address") {
                    auto slot = slots.find(line[2]);
                    if (slot == slots.end()) invalid(line.line);
                    emit("stack_address", {9, slot->second});
                } else {
                    value(9, line[2]);
                    if (op == "load") load(9, 9, line.arg(3, 0), line.arg(4, 64));
                    else if (op == "signed") emit("signed_word");
                    else if (op == "word") emit("unsigned_word");
                    else if (op == "byte") emit("extend_integer", {9, 9, 8, 0});
                    else if (op != "move") {
                        value(10, line[3]);
                        if (op == "index") emit("index_address", {line.arg(4, 3)});
                        else if (op == "choose") {
                            value(11, line[4]);
                            emit("choose_word");
                        } else binary(line);
                    }
                }
                assign(line[1], 9);
            }

            void binary(const instruction& line) {
                static const std::map<text, unsigned> conditions{
                    {"eq", 0}, {"ne", 1}, {"uge", 2}, {"ult", 3}, {"ugt", 8},
                    {"ule", 9}, {"sge", 10}, {"slt", 11}, {"sgt", 12}, {"sle", 13}
                };
                static constexpr text arithmetic[] = {
                    "add", "sub", "mul", "and", "or", "xor", "shl", "lshr", "ashr", "sdiv", "udiv", "srem", "urem"
                };
                auto bits = line.arg(4, 64);
                if (bits != 64 && bits != 32 && bits != 8) invalid(line.line);
                if (auto it = conditions.find(line[0]); it != conditions.end())
                    emit("compare_words", {bits == 64, it->second});
                else {
                    if (!std::ranges::contains(arithmetic, line[0])) invalid(line.line);
                    emit("word_" + std::string(line[0]), {bits == 64});
                    if (bits == 8) emit("extend_integer", {9, 9, 8, 0});
                }
            }
            void patch(unsigned from, unsigned to, bool conditional) {
                auto distance = to - from;
                const auto& branch = conditional ? target.encode("jump_if_zero", {9, distance}) : target.encode("jump", {distance});
                if (branch.size() != 4) invalid("branch width");
                image.bytes.replace(from, 4, branch);
            }

        public:
            explicit procedure(assembler& target) : target(target) {}

            function_image compile(const instruction& header, std::span<const instruction> body) {
                image.exported = header[0] == "export";
                image.name = header[1];
                if (header.words.size() > 4096 || body.empty()) invalid(header.line);
                for (const auto& line : body) {
                    if (line[0] != "call" && line[0] != "varcall") continue;
                    const auto start = first_argument(line) + registers(line);
                    if (line.words.size() > 4096) invalid(line.line);
                    if (line.words.size() > start)
                        bytes = std::max(bytes, static_cast<unsigned>(line.words.size() - start) * 8);
                }
                for (unsigned i = 2; i < header.words.size(); ++i) {
                    if (i < 10) assign(header[i], i - 2);
                    else {
                        load(9, 29, 16 + (i - 10) * 8);
                        assign(header[i], 9);
                    }
                }
                for (const auto& line : body) lower(line);
                for (auto branch : jumps) {
                    auto it = labels.find(branch.label);
                    if (it == labels.end()) invalid(branch.label);
                    patch(branch.pc, it->second, branch.conditional);
                }
                auto& prologue = target.encode("bootstrap_frame", {(bytes + 15) & ~15u});
                for (auto& ref : image.relocations) ref.offset += static_cast<unsigned>(prologue.size());
                image.bytes.insert(0, prologue);
                return std::move(image);
            }

            // The object writer already supports a single module initializer.
            // Materialize text pointers there, after Darwin applies the slide.
            function_image initialize(const std::vector<std::pair<std::string, std::string>>& strings, const std::vector<std::string>& initializers, bool release) {
                image.name = ".jv.bootstrap.init";
                image.exported = false;
                image.initializer_relocation = target.initializer;
                emit("bootstrap_frame", {0});
                for (auto [record, data] : strings) {
                    address(9, record);
                    address(10, data);
                    store(10, 9, 8);
                }
                if (release) {
                    address(0, ".rt.release");
                    invoke("atexit");
                }
                for (const auto& name : initializers) invoke(name);
                emit("end_frame");
                return std::move(image);
            }
        };

        class module {
            assembler& target;
            std::vector<function_image> functions;
            std::vector<data_image> data;
            std::vector<std::pair<std::string, std::string>> strings;
            std::vector<std::string> initializers;
            std::map<text, std::vector<instruction>> library;

            void global(const instruction& line) {
                auto id = std::string(line[1]);
                if (line[0] == "init") {
                    initializers.push_back(std::move(id));
                    return;
                }
                if (line[0] == "global") {
                    data.emplace_back(id, std::string(8, '\0'), 8, true);
                    return;
                }
                auto raw = line.words.size() == 2 ? text{} : line[2];
                if (raw.size() % 2) invalid(line.line);
                std::string bytes;
                for (; !raw.empty(); raw.remove_prefix(2))
                    bytes.push_back(static_cast<char>(number(raw.substr(0, 2), 16)));
                if (line[0] == "text") {
                    std::string header(16, '\0');
                    for (unsigned i = 0; i < 8; ++i) header[i] = static_cast<char>(std::uint64_t(bytes.size()) >> (i * 8));
                    data.emplace_back(id, header, 8, true);
                    strings.emplace_back(id, id + ".data");
                    id += ".data";
                } else if (line[0] != "bytes") invalid(line.line);
                bytes.push_back(0);
                data.emplace_back(std::move(id), std::move(bytes));
            }

            void read(text source, bool runtime) {
                std::vector<instruction> code;
                while (!source.empty()) {
                    auto row = source.substr(0, source.find('\n'));
                    source.remove_prefix(std::min(source.size(), row.size() + 1));
                    instruction line(row);
                    if (line.words.empty()) continue;
                    if (line[0] == "end") {
                        if (code.empty()) invalid(row);
                        if (runtime) library.emplace(code.front()[1], code);
                        else compile(code);
                        code.clear();
                    } else if (!code.empty() || line[0] == "local" || line[0] == "export") code.push_back(std::move(line));
                    else global(line);
                }
                if (!code.empty()) invalid(code.front().line);
            }

            void compile(const std::vector<instruction>& code) {
                functions.push_back(procedure(target).compile(code.front(), std::span(code).subspan(1)));
            }
        public:
            explicit module(assembler& target) : target(target) {}

            std::string assemble(text source) {
                read(source, false);
                if (functions.empty()) invalid("empty module");
                read(runtime_source, true);
                std::set<std::string> requested;
                for (std::size_t i = 0; i < functions.size(); ++i) {
                    // Appending a reachable procedure can reallocate functions.
                    const auto refs = functions[i].relocations;
                    for (const auto& ref : refs) {
                        if (!ref.symbol.starts_with(".rt.") || ref.type != target.call ||
                            !requested.emplace(ref.symbol).second) continue;
                        auto it = library.find(ref.symbol);
                        if (it == library.end()) invalid(ref.symbol);
                        compile(it->second);
                    }
                }
                bool release = requested.contains(".rt.alloc");
                if (release && !requested.contains(".rt.release")) compile(library.at(".rt.release"));
                if (release || !strings.empty() || !initializers.empty()) functions.push_back(procedure(target).initialize(strings, initializers, release));
                return write_object(target.format, target.cpu, functions, data);
            }
        };
    }
}

namespace mamba {
    std::string assemble_bootstrap(const compilation_context& context, std::string_view source) {
        const auto it = context.machines.find("aarch64_bootstrap");
        if (it == context.machines.end()) throw std::invalid_argument("missing aarch64_bootstrap architecture");
        machine::program program{context, {type_symbol::error}};
        machine::assembler target(program, it->second, context.files.at(0).syntax.language);
        return machine::module(target).assemble(source);
    }
}
