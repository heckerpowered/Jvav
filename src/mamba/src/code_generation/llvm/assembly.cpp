#include "fault_access.h"
#include <code_generation/llvm/assembly.h>
#include <code_generation/llvm/emitter.h>
#include <code_generation/llvm/x86.h>
#include <code_generation/source_error.h>
#include <code_analysis/assembly.h>
#include <code_analysis/binding/operations.h>
#include <messages.h>

#include <llvm/ADT/FloatingPointMode.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/InlineAsm.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Module.h>
#include <llvm/MC/MCAsmBackend.h>
#include <llvm/MC/MCAsmInfo.h>
#include <llvm/MC/MCCodeEmitter.h>
#include <llvm/MC/MCContext.h>
#include <llvm/MC/MCInst.h>
#include <llvm/MC/MCInstrInfo.h>
#include <llvm/MC/MCObjectFileInfo.h>
#include <llvm/MC/MCObjectWriter.h>
#include <llvm/MC/MCParser/MCAsmParser.h>
#include <llvm/MC/MCParser/MCTargetAsmParser.h>
#include <llvm/MC/MCRegisterInfo.h>
#include <llvm/MC/MCStreamer.h>
#include <llvm/MC/MCSubtargetInfo.h>
#include <llvm/MC/MCSymbol.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <set>
#include <stdexcept>

namespace mamba::codegen {
    namespace {
#include "target_feature_names.inc"

        // The target feature spelling is independent of Jvav's enum spelling.
        std::string feature_name(std::string_view name, bool arm) {
            using aliases = std::span<const std::pair<std::string_view, std::string_view>>;
            for (const auto& [spelling, key] : arm ? aliases(aarch64_feature_names) : aliases(x86_64_feature_names))
                if (name == spelling) return std::string(key);
            std::string result(name);
            std::ranges::replace(result, '_', '-');
            return result;
        }

        std::optional<bool> processor_feature(const llvm::MCSubtargetInfo& target, std::string_view name) {
            auto key = [](const auto& feature) -> std::string_view {
                if constexpr (requires { feature.key(); }) return feature.key();
                else return feature.Key;
            };
            const auto features = target.getAllProcessorFeatures();
            const auto it = std::ranges::lower_bound(features, name, {}, key);
            if (it == features.end() || key(*it) != name) return {};
            return target.getFeatureBits()[it->Value];
        }

        // The x86 assembler accepts extensions even when a target lacks them.
        // Use the matched encoding, since e.g. an XMM operand can occur in
        // legacy SSE, VEX or EVEX forms with different feature requirements.
        std::string x86_feature(std::string_view predicate) {
            if (predicate.starts_with("Has")) predicate.remove_prefix(3);
            else if (predicate.starts_with("UseSSE") || predicate == "UseSSSE3" || predicate == "UseAVX") predicate.remove_prefix(3);
            else return {};

            static constexpr std::pair<std::string_view, std::string_view> aliases[] = {
                { "SSE1", "sse" }, { "SSE41", "sse4.1" }, { "SSE42", "sse4.2" },
                { "AVX512", "avx512f" }, { "VLX", "avx512vl" }, { "BWI", "avx512bw" },
                { "DQI", "avx512dq" }, { "CDI", "avx512cd" }, { "AVX10_2", "avx10.2" },
                { "RDRAND", "rdrnd" }, { "LAHFSAHF", "sahf" }, { "PrefetchW", "prfchw" }
            };
            for (const auto& [name, feature] : aliases) if (name == predicate) return std::string(feature);
            static constexpr std::string_view extensions[] = {
                "FP16", "BF16", "BMM", "VNNI", "IFMA", "BITALG", "VBMI", "VBMI2", "VPOPCNTDQ", "VP2INTERSECT"
            };
            const auto name = llvm::StringRef(predicate).lower();
            if (std::ranges::contains(extensions, predicate)) return "avx512" + name;
            if (predicate.starts_with("AMX")) return "amx-" + name.substr(3);
            return name;
        }

        std::string_view virtualization_feature(std::string_view mnemonic) {
            static constexpr std::string_view vmx[] = {
                "vmcall", "vmclear", "vmfunc", "vmlaunch", "vmptrld", "vmptrst", "vmread", "vmresume",
                "vmwrite", "vmxoff", "vmxon", "invept", "invvpid"
            };
            static constexpr std::string_view svm[] = {
                "vmrun", "vmmcall", "vmload", "vmsave", "stgi", "clgi", "invlpga"
            };
            if (std::ranges::contains(vmx, mnemonic)) return "vmx";
            if (std::ranges::contains(svm, mnemonic)) return "svm";
            return {};
        }

        // Some Intel extensions have encodings without a TableGen predicate.
        // In particular, APX extends old instructions with R16 through R31
        // without changing the matched opcode.
        std::string_view additional_x86_feature(std::string_view name) {
            if (name.starts_with("ccmp") || name.starts_with("ctest")) return "ccmp";
            if (name.starts_with("setzu")) return "zu";
            if (name == "push2" || name == "pop2" || name == "push2p" || name == "pop2p") return "push2pop2";
            if (name == "pushp" || name == "popp") return "ppx";
            if (name == "adcx" || name == "adox") return "adx";
            if (name == "invpcid" || name == "jmpabs") return name;
            if (name == "wrpkru" || name == "rdpkru") return "pku";
            if (name == "xgetbv" || name == "xsetbv") return "xsave";
            return {};
        }

        bool extended_x86_register(llvm::StringRef name) {
            if (!name.consume_front("R")) return false;
            if (name.size() == 3 && llvm::StringRef("BWD").contains(name.back())) name = name.drop_back();
            return name.size() == 2 && name >= "16" && name <= "31" && name[1] >= '0' && name[1] <= '9';
        }

        // LLVM's instruction tables use several names for the same storage.
        // Report the full register so a narrow write also kills wider live values.
        std::string clobber_name(const llvm::MCRegisterInfo& registers, llvm::MCRegister reg, bool arm) {
            auto name = llvm::StringRef(registers.getName(reg)).lower();
            if (arm) {
                if (name == "fp") return "x29";
                if (name == "lr") return "x30";
                if (name == "sp" || name == "wsp" || name == "xzr" || name == "wzr") return {};
                if (name.starts_with('w')) name[0] = 'x';
                if (name.size() > 1 && name[1] >= '0' && name[1] <= '9' && std::string_view("bhsdq").contains(name[0])) name[0] = 'v';
                if (name.starts_with("pn")) name.erase(1, 1);
                return find_register(instruction_set::aarch64, name) ? name : std::string{};
            }

            // For example, AL, AH, AX and EAX all overlap RAX.
            for (auto parent : registers.superregs(reg)) {
                const auto alias = llvm::StringRef(registers.getName(parent)).lower();
                if (alias.starts_with('r') && find_register(instruction_set::x86_64, alias)) name = alias;
            }
            if (name == "rsp" || name == "rip") return {};
            if (name.starts_with("st") && name.size() == 3) return "st(" + name.substr(2) + ")";
            return find_register(instruction_set::x86_64, name) ? name : std::string{};
        }

        std::string arm_operand(std::string_view operand) {
            // Shifts and index extensions can appear inside an address as
            // well as in a separate operand, as in [x0, w1, uxtw(2)].
            static constexpr std::string_view modifiers[] = {
                "lsl", "lsr", "asr", "ror", "msl", "uxtb", "uxth", "uxtw", "uxtx", "sxtb", "sxth", "sxtw", "sxtx", "mul"
            };
            const auto open = operand.find('(');
            if (open == std::string_view::npos) return std::string(operand);
            const auto close = operand.find(')', open);
            if (close == std::string_view::npos) return std::string(operand);
            const auto start = operand.substr(0, open).find_last_of("[,") + 1;
            const auto modifier = operand.substr(start, open - start);
            if (!std::ranges::contains(modifiers, modifier)) return std::string(operand);
            auto result = std::string(operand.substr(0, open));
            result += modifier == "mul" ? " " : " #";
            result += operand.substr(open + 1, close - open - 1);
            result += operand.substr(close + 1);
            return result;
        }

        struct assembly_source {
            std::size_t file;
            const language_pack& language;
            bool mixed;
            bool intel = false;
            bool calls = false;
            bool stack_neutral = true;
            std::string text;
            std::vector<const assembly_instruction*> lines;
            std::set<std::string> written;
            std::optional<source_error> error;
            std::vector<std::string> callback_names;
            unsigned alignment = 1;

            void render(const assembly_expression& code, std::span<const std::string_view> features, std::string_view label_prefix) {
                const bool arm = code.target == instruction_set::aarch64;
                intel = !arm;
                // In Intel inline assembly a reference such as 1b can be a
                // binary literal. Give every label a target-local spelling.
                std::map<std::string_view, std::string> labels;
                for (std::size_t i = 0; i < code.instructions.size(); ++i) {
                    const auto& instruction = code.instructions[i];
                    if (instruction.mnemonic != "label") continue;
                    const auto& args = instruction.operands;
                    const auto label = std::string(label_prefix) + std::to_string(i);
                    if (args.size() != 1 || find_register(code.target, args.front()) || !labels.emplace(args.front(), label).second)
                        throw source_error(file, instruction.span, language(msg::instruction_label));
                }

                for (std::size_t i = 0; i < code.instructions.size(); ++i) {
                    const auto& instruction = code.instructions[i];
                    if (instruction.mnemonic == "label") {
                        text += labels.at(instruction.operands.front()) + ":\n";
                        lines.push_back(&instruction);
                        continue;
                    }
                    if (!arm && x86::prefix(instruction.mnemonic)) {
                        if (!instruction.operands.empty() || i + 1 == code.instructions.size() || !x86::accepts_prefix(instruction.mnemonic, code.instructions[i + 1]))
                            throw source_error(file, instruction.span, language(msg::llvm_assembly_prefix, instruction.mnemonic));
                        text += instruction.mnemonic + " ";
                        ++i;
                    }
                    const auto& op = code.instructions[i];
                    if (op.mnemonic == "code_align") {
                        unsigned bytes = 0;
                        if (op.operands.size() != 1 || mixed) throw source_error(file, op.span, language(msg::native_code_alignment));
                        const auto& value = op.operands.front();
                        const auto end = value.data() + value.size();
                        const auto parsed = std::from_chars(value.data(), end, bytes);
                        if (parsed.ec != std::errc{} || parsed.ptr != end || !std::has_single_bit(bytes) || bytes > 4096)
                            throw source_error(file, op.span, language(msg::native_code_alignment));
                        alignment = std::max(alignment, bytes);
                        text += ".balign " + value + "\n";
                        lines.push_back(&op);
                        continue;
                    }
                    if (op.mnemonic == (arm ? "bl" : "call") && op.operands.size() == 1 && op.operands.front().starts_with("symbol_of(")) {
                        const auto& operand = op.operands.front();
                        if (mixed || !operand.ends_with(')')) throw source_error(file, op.span, language(msg::native_symbol_operand));
                        // Check the direct-call encoding with a local label. Only the
                        // final LLVM operand can introduce a symbol relocation.
                        const auto target = std::string(label_prefix) + "callee" + std::to_string(callback_names.size());
                        callback_names.push_back(operand.substr(10, operand.size() - 11));
                        text += op.mnemonic + " " + target + "\n" + target + ":\n";
                        lines.push_back(&op);
                        lines.push_back(&op);
                        continue;
                    }
                    if (!arm) {
                        const auto feature = virtualization_feature(op.mnemonic);
                        if (!feature.empty() && !std::ranges::contains(features, feature))
                            throw source_error(file, op.span, language(msg::llvm_assembly_requirement, feature));
                        const auto statement = x86::render(op, labels);
                        if (!statement) throw source_error(file, op.span, language(msg::instruction_syntax));
                        if (statement->att_syntax) {
                            intel = false;
                            // Generated directives have their own source lines
                            // and cannot affect the following Jvav statement.
                            text += ".att_syntax\n" + statement->text + "\n.intel_syntax noprefix";
                            lines.push_back(&op);
                            lines.push_back(&op);
                        } else {
                            text += statement->text;
                        }
                    } else {
                        text += op.mnemonic;
                        for (std::size_t j = 0; j < op.operands.size(); ++j) {
                            text += j == 0 ? " " : ", ";
                            const auto& arg = op.operands[j];
                            const auto label = labels.find(arg);
                            if (label != labels.end() && j + 1 == op.operands.size() && arm_label_operand(op.mnemonic))
                                text += label->second;
                            else text += arm_operand(arg);
                        }
                    }
                    text += '\n';
                    lines.push_back(&op);
                }
                if (!arm && !intel) {
                    // LLVM's Intel template expander drops the dollar sign on
                    // AT&T immediates. That can turn a shift into a memory read.
                    // Use explicit dialect boundaries for a mixed sequence.
                    text = ".intel_syntax noprefix\n" + text + ".att_syntax\n";
                    lines.insert(lines.begin(), &code.instructions.front());
                    lines.push_back(&code.instructions.back());
                }
            }

            std::string inline_template(std::string_view label_prefix) && {
                const bool local_labels = text.contains(label_prefix);
                if (!local_labels && !text.contains('$')) return std::move(text);
                std::string result;
                result.reserve(text.size());
                for (std::string_view rest = text; !rest.empty();) {
                    if (local_labels && rest.starts_with(label_prefix)) {
                        rest.remove_prefix(label_prefix.size());
                        if (rest.starts_with("callee")) {
                            // Render only the reference as an LLVM operand. The
                            // second occurrence defines the encoding probe's label.
                            const auto end = rest.find_first_of(":\n");
                            if (rest[end] == ':') rest.remove_prefix(end + 1);
                            else {
                                // Even an exported name such as rax denotes a symbol here.
                                result += "\"${" + std::string(rest.substr(6, end - 6)) + ":c}\"";
                                rest.remove_prefix(end);
                            }
                            continue;
                        }
                        // Inlining, unrolling and specialization can all duplicate labels.
                        result += label_prefix;
                        result += "${:uid}_";
                    } else {
                        if (rest.front() == '$') result += '$';
                        result += rest.front();
                        rest.remove_prefix(1);
                    }
                }
                return result;
            }

            const assembly_instruction& operation(unsigned line) const {
                return *lines[line && line <= lines.size() ? line - 1 : 0];
            }

            void diagnostic(const llvm::SMDiagnostic& diagnostic) {
                if (error || diagnostic.getKind() == llvm::SourceMgr::DK_Note) return;
                error.emplace(file, operation(diagnostic.getLineNo()).span, language(msg::llvm_assembly, diagnostic.getMessage().str()));
            }

            void reject_external_symbols(const llvm::MCContext& context) const {
                // In Intel syntax a misspelled register may be parsed as an
                // absolute memory operand and silently introduce a relocation.
                for (const auto& item : context.getSymbols()) {
                    const auto* symbol = context.lookupSymbol(item.getKey());
                    if (!symbol || symbol->isDefined()) continue;
                    const auto name = symbol->getName().str();
                    for (const auto* line : lines) {
                        if (std::ranges::any_of(line->operands, [&](const auto& arg) { return arg.contains(name); }))
                            throw source_error(file, line->span, language(msg::llvm_assembly_symbol, name));
                    }
                }
            }
        };

        class checked_emitter final : public llvm::MCCodeEmitter {
            std::unique_ptr<llvm::MCCodeEmitter> encoder;
            const llvm::MCInstrInfo& instructions;
            const llvm::MCRegisterInfo& registers;
            const llvm::SourceMgr& manager;
            assembly_source& source;

            void record_write(llvm::MCRegister reg, bool arm) const {
                if (!reg) return;
                const auto add = [&](llvm::MCRegister part) {
                    if (auto name = clobber_name(registers, part, arm); !name.empty()) source.written.insert(std::move(name));
                };
                // MC can represent a pair or tuple as one physical register.
                if (llvm::StringRef(registers.getName(reg)).contains('_')) {
                    for (auto part : registers.subregs(reg)) add(part);
                } else {
                    add(reg);
                }
            }

            void record_writes(const llvm::MCInst& instruction, const llvm::Triple& triple) const {
                const auto& desc = instructions.get(instruction.getOpcode());
                const bool arm = triple.isAArch64();
                auto check_stack = [&](llvm::MCRegister reg) {
                    if (!reg) return;
                    const auto name = llvm::StringRef(registers.getName(reg));
                    if (name == "RSP" || name == "ESP" || name == "SP" || name == "WSP") source.stack_neutral = false;
                };
                for (const auto& operand : instruction) if (operand.isReg()) check_stack(operand.getReg());
                for (auto reg : desc.implicit_defs()) check_stack(reg);
                if (desc.isBranch() || desc.isCall() || desc.isReturn()) source.stack_neutral = false;
                const auto definitions = std::min<unsigned>(desc.getNumDefs(), instruction.getNumOperands());
                for (unsigned i = 0; i < definitions; ++i) {
                    const auto& operand = instruction.getOperand(i);
                    if (operand.isReg()) record_write(operand.getReg(), arm);
                }
                for (const auto reg : desc.implicit_defs()) record_write(reg, arm);
                if (!desc.isCall()) return;

                // The instruction names the call target. The callee may also
                // overwrite volatile registers, including upper vector lanes.
                source.calls = true;
                if (arm) {
                    for (unsigned i = 0; i <= 17; ++i) source.written.insert("x" + std::to_string(i));
                    if (!triple.isOSDarwin() && !triple.isOSWindows() && !triple.isAndroid()) source.written.insert("x18");
                    source.written.insert("x30");
                    for (unsigned i = 0; i < 32; ++i) source.written.insert("v" + std::to_string(i));
                } else {
                    source.written.insert({ "rax", "rcx", "rdx", "r8", "r9", "r10", "r11" });
                    if (!triple.isOSWindows()) source.written.insert({ "rsi", "rdi" });
                    for (unsigned i = 0; i < 16; ++i) source.written.insert("xmm" + std::to_string(i));
                }
            }

            void check_features(const llvm::MCInst& instruction, const assembly_instruction& operation, const llvm::MCSubtargetInfo& target) const {
                const auto require = [&](std::string_view feature) {
                    if (feature.empty() || source.error || processor_feature(target, feature) != false) return;
                    source.error.emplace(source.file, operation.span, source.language(msg::llvm_assembly_requirement, feature));
                };
                if (target.getTargetTriple().isAArch64()) {
                    // LLVM accepts these as aliases of a system register write
                    // even without the streaming-mode extension.
                    if (operation.mnemonic == "smstart" || operation.mnemonic == "smstop") require("sme");
                    return;
                }
                require(additional_x86_feature(operation.mnemonic));
                for (const auto& operand : instruction) {
                    if (operand.isReg() && operand.getReg() && extended_x86_register(registers.getName(operand.getReg()))) require("egpr");
                }
                const auto opcode = instructions.getName(instruction.getOpcode());
                const auto predicates = instruction_predicates(instruction_set::x86_64, opcode);
                for (const auto item : predicates | std::views::split(std::string_view(", "))) {
                    // Negative predicates and scheduling preferences are not
                    // ISA requirements. Only a CPU feature can be disabled.
                    require(x86_feature(std::string_view(item.begin(), item.end())));
                }
            }

        public:
            checked_emitter(std::unique_ptr<llvm::MCCodeEmitter> encoder, const llvm::MCInstrInfo& instructions, const llvm::MCRegisterInfo& registers, const llvm::SourceMgr& manager, assembly_source& source) :
                encoder(std::move(encoder)), instructions(instructions), registers(registers), manager(manager), source(source) {}

            void encodeInstruction(const llvm::MCInst& instruction, llvm::SmallVectorImpl<char>& bytes, llvm::SmallVectorImpl<llvm::MCFixup>& fixups, const llvm::MCSubtargetInfo& target) const override {
                if (!source.error) {
                    const auto loc = instruction.getLoc();
                    const auto line = loc.isValid() ? manager.FindLineNumber(loc) : 1;
                    const auto& operation = source.operation(line);
                    check_features(instruction, operation, target);
                    if (!source.error && (source.mixed || (uses_kernel_faults(target.getTargetTriple()) && &operation != source.lines.back())))
                        record_writes(instruction, target.getTargetTriple());
                }
                encoder->encodeInstruction(instruction, bytes, fixups, target);
            }
        };

        // Assemble the entire sequence so the target can check addressing,
        // labels and fixups before either an IR file or an object is published.
        void check_encoding(assembly_source& source, const llvm::TargetMachine& machine, const std::string& features) {
            const auto& target = machine.getTarget();
            const auto& triple = machine.getTargetTriple();
            const auto& registers = mc_table(machine.getMCRegisterInfo());
            const auto& info = mc_table(machine.getMCAsmInfo());
            const auto& instructions = mc_table(machine.getMCInstrInfo());
            std::unique_ptr<llvm::MCSubtargetInfo> variant;
            if (!features.empty()) {
#if LLVM_VERSION_MAJOR >= 22
                const auto& architecture = triple;
#else
                const auto& architecture = triple.str();
#endif
                variant.reset(target.createMCSubtargetInfo(architecture, machine.getTargetCPU(), features));
                if (!variant) throw std::runtime_error(source.language(msg::llvm_unavailable));
            }
            const auto& processor = variant ? *variant : mc_table(machine.getMCSubtargetInfo());
            const auto& options = machine.Options.MCOptions;
            llvm::SourceMgr manager;
            manager.AddNewSourceBuffer(llvm::MemoryBuffer::getMemBuffer(source.text), llvm::SMLoc{});
            manager.setDiagHandler([](const llvm::SMDiagnostic& diagnostic, void* context) {
                static_cast<assembly_source*>(context)->diagnostic(diagnostic);
            }, &source);
#if LLVM_VERSION_MAJOR >= 23
            llvm::MCContext context(triple, info, registers, processor, &manager);
#else
            llvm::MCContext context(triple, &info, &registers, &processor, &manager, &options);
#endif
            context.setDiagnosticHandler([&](const llvm::SMDiagnostic& diagnostic, auto&&...) { source.diagnostic(diagnostic); });
            std::unique_ptr<llvm::MCObjectFileInfo> object(target.createMCObjectFileInfo(context, true));
            context.setObjectFileInfo(object.get());

            llvm::SmallVector<char, 0> bytes;
            llvm::raw_svector_ostream output(bytes);
            std::unique_ptr<llvm::MCAsmBackend> backend(target.createMCAsmBackend(processor, registers, options));
            std::unique_ptr<llvm::MCCodeEmitter> encoder(target.createMCCodeEmitter(instructions, context));
            if (!backend || !encoder) throw std::runtime_error(source.language(msg::llvm_unavailable));
            encoder = std::make_unique<checked_emitter>(std::move(encoder), instructions, registers, manager, source);
            auto writer = backend->createObjectWriter(output);
            std::unique_ptr<llvm::MCStreamer> stream(target.createMCObjectStreamer(triple, context, std::move(backend), std::move(writer), std::move(encoder), processor));
            std::unique_ptr<llvm::MCAsmParser> parser(llvm::createMCAsmParser(manager, context, *stream, info));
#if LLVM_VERSION_MAJOR >= 23
            std::unique_ptr<llvm::MCTargetAsmParser> syntax(target.createMCAsmParser(processor, *parser, instructions));
#else
            std::unique_ptr<llvm::MCTargetAsmParser> syntax(target.createMCAsmParser(processor, *parser, instructions, options));
#endif
            if (!syntax) throw std::runtime_error(source.language(msg::llvm_unavailable));
            parser->setTargetParser(*syntax);
            if (source.intel) parser->setAssemblerDialect(1);
            const bool failed = parser->Run(false, true);
            if (source.error) throw *source.error;
            if (failed) throw source_error(source.file, source.operation(1).span, source.language(msg::instruction_syntax));
            source.reject_external_symbols(context);
            stream->finish();
            if (source.error) throw *source.error;
        }
    } // namespace

    std::string target_features(const llvm::Target& target, const llvm::Triple& triple, std::span<const std::string_view> features, const language_pack& language) {
        if (features.empty()) return {};
#if LLVM_VERSION_MAJOR >= 22
        const auto& architecture = triple;
#else
        const auto& architecture = triple.str();
#endif
        std::unique_ptr<llvm::MCSubtargetInfo> processor(target.createMCSubtargetInfo(architecture, "generic", ""));
        if (!processor) throw std::runtime_error(language(msg::llvm_unavailable));

        const bool arm = triple.getArch() == llvm::Triple::aarch64;
        std::string flags;
        auto enable = [&](std::string_view name, std::string_view feature) {
            if (name.ends_with("-mode") || name.starts_with("reserve-") || name == "x32" || !processor_feature(*processor, name).has_value())
                throw std::invalid_argument(language(msg::llvm_assembly_feature, feature));
            if (!flags.empty()) flags += ',';
            flags += '+';
            flags += name;
        };
        for (const auto feature : features) {
            if (!arm && (feature == "vmx" || feature == "svm")) continue;
            const auto name = feature_name(feature, arm);
            // LLVM models the individual APX Foundation instruction groups.
            if (!arm && name == "apxf" && !processor_feature(*processor, name).has_value()) {
                for (const auto key : {"egpr", "push2pop2", "ppx", "ndd", "ccmp", "nf", "cf", "zu", "jmpabs"}) enable(key, feature);
            } else enable(name, feature);
        }
        return flags;
    }

    native_assembly::native_assembly(const compilation_context& compilation, const llvm::TargetMachine& target, std::span<const std::string_view> features) :
        context(compilation), feature_flags(target.getTargetFeatureString().str()) {
        const auto& triple = target.getTargetTriple();
        std::vector<symbol_id> pending;
        for (std::size_t index = 0; index < compilation.files.size(); ++index) {
            const auto& file = compilation.files[index];
            const auto& tree = file.syntax.tree;
            const auto& language = file.syntax.language;
            const auto collect = [&](const control_flow_graph& graph, std::optional<symbol_id> function) {
                for (const auto& block : graph.blocks) {
                    if (!block.reachable) continue;
                    for (const auto node : block.operations) {
                        const auto* code = std::get_if<assembly_expression>(&tree[node].value);
                        if (!code) continue;
                        const bool arm = code->target == instruction_set::aarch64 && triple.getArch() == llvm::Triple::aarch64;
                        const bool x86 = code->target == instruction_set::x86_64 && triple.getArch() == llvm::Triple::x86_64;
                        if (!arm && !x86) throw source_error(index, tree[node].span, language(msg::llvm_assembly_target, triple.str()));

                        if (code->bound_operands) continue;
                        const bool complete = code->terminates && function && code == instruction_body(compilation, *function);
                        if (complete) bodies.emplace(&graph, code);
                        if (native_callers.insert(&graph).second && function) pending.push_back(*function);
                        if (sequences.contains(code)) continue;
                        assembly_source source{ index, language, !complete };
                        const auto prefix = (triple.isOSDarwin() ? "Ljvav_asm_" : ".Ljvav_asm_") + std::to_string(sequences.size()) + "_";
                        source.render(*code, features, prefix);
                        auto& sequence = sequences[code];
                        // An optional ISA is scoped to a complete library instruction
                        // body. Never enable it on the caller performing the CPU check.
                        if (complete) {
                            const auto extra = detail::operation(compilation, *function, "native_features");
                            if (!extra.empty()) {
                                if (!feature_flags.empty()) sequence.features = feature_flags + ",";
                                sequence.features += extra;
                            }
                        }
                        check_encoding(source, target, sequence.features);
                        sequence.intel = source.intel;
                        sequence.calls = source.calls;
                        // A bare recovery jumps straight to the epilogue. It
                        // cannot repair an interrupted stack adjustment.
                        sequence.recoverable = !uses_kernel_faults(triple) || source.stack_neutral;
                        sequence.constraints = "~{memory}";
                        if (!complete) {
                            source.written.insert(arm ? "cc" : "flags");
                            for (const auto& name : source.written) sequence.constraints += ",~{" + name + "}";
                        } else if (uses_kernel_faults(triple) && source.stack_neutral && sequence.features.empty() &&
                                   source.text.ends_with("\nret\n") && source.callback_names.empty()) {
                            sequence.leaf_clobbers = arm ? "~{memory},~{cc}" : "~{memory},~{flags}";
                            for (const auto& name : source.written) sequence.leaf_clobbers += ",~{" + name + "}";
                        }
                        for (const auto* line : source.lines) {
                            locations.push_back({ index, line->span });
                            sequence.lines.push_back(static_cast<unsigned>(locations.size()));
                        }
                        sequence.alignment = source.alignment;
                        sequence.text = std::move(source).inline_template(prefix);
                        for (std::size_t i = 0; i < source.callback_names.size(); ++i) {
                            const auto& declaration = compilation.function_syntax(*function);
                            const auto& parameters = std::get<function_symbol>(compilation[*function].value).parameters;
                            const auto param = std::ranges::find_if(parameters, [&](auto p) { return compilation[p].name == source.callback_names[i]; });
                            if (!declaration.naked || param == parameters.end() || !std::get<parameter_symbol>(compilation[*param].value).requires_constant)
                                throw source_error(index, tree[node].span, language(msg::native_symbol_operand));
                            const auto slot = std::count_if(parameters.begin(), param, [&](auto p) { return std::get<parameter_symbol>(compilation[p].value).requires_constant; });
                            sequence.callback_indices.push_back(slot);
                            sequence.constraints = "s," + sequence.constraints;
                        }
                    }
                }
            };
            if (const auto* graph = function_body(file).initializer()) collect(*graph, {});
            const auto& unit = std::get<compilation_unit>(tree[tree.root].value);
            for (const auto node : unit.members) {
                const auto* declaration = std::get_if<function_declaration>(&tree[node].value);
                if (!declaration || declaration->external()) continue;
                const auto id = file.symbol_for(node).value();
                for (const auto instance : compilation.runtime_instances(id)) {
                    const auto& graph = *compilation.runtime_body(id, instance).flow_for(node);
                    collect(graph, id);
                    if (!declaration->naked || !declaration->has_constant_parameters()) continue;
                    auto& targets = callbacks[compilation.runtime_name(id, instance)];
                    for (const auto& argument : file.instances.at(node.index)[instance].arguments) {
                        const auto* address = std::get_if<static_address>(&argument);
                        if (!address || !address->file) throw source_error(index, declaration->name, language(msg::native_symbol_operand));
                        const symbol_id target{ *address->file, address->symbol };
                        const auto& callee = compilation[target];
                        const auto& signature = std::get<function_symbol>(callee.value);
                        if (declaration->contracts.noalloc && !signature.inferred_noalloc)
                            throw source_error(target.file_index, callee.name_span, language(msg::noalloc_effect, callee.name));
                        targets.push_back(target);
                    }
                }
            }
        }
        if (!pending.empty()) collect_callers(compilation, std::move(pending));
    }

    // A helper may change the floating-point environment even when the call
    // will later be inlined. Decide how to emit its callers before building IR.
    void native_assembly::collect_callers(const compilation_context& compilation, std::vector<symbol_id> pending) {
        std::unordered_map<const symbol*, std::vector<symbol_id>> callers;
        for (const auto& file : compilation.files) {
            const auto& tree = file.syntax.tree;
            for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
                const auto* declaration = std::get_if<function_declaration>(&tree[node].value);
                if (!declaration || !declaration->body()) continue;
                const auto caller = file.symbol_for(node).value();
                if (compilation.runtime_instances(caller).empty()) continue;
                const auto start = tree[*declaration->body()].span.offset;
                for (auto i = node.index; i > 0 && tree.nodes[i - 1].span.offset >= start; --i) {
                    if (!std::holds_alternative<call_expression>(tree.nodes[i - 1].value)) continue;
                    if (const auto id = file.symbol_for({ i - 1 })) callers[&compilation[*id]].push_back(caller);
                }
            }
        }
        while (!pending.empty()) {
            const auto edges = callers.extract(&compilation[pending.back()]);
            pending.pop_back();
            if (edges.empty()) continue;
            for (const auto caller : edges.mapped()) {
                const auto node = std::get<function_symbol>(compilation[caller].value).declaration;
                for (const auto instance : compilation.runtime_instances(caller)) {
                    const auto* graph = compilation.runtime_body(caller, instance).flow_for(node);
                    if (native_callers.insert(graph).second) pending.push_back(caller);
                }
            }
        }
    }

    bool native_assembly::emit_body(llvm::IRBuilder<>& builder, llvm::Function& function, const control_flow_graph& graph) const {
        const auto found = bodies.find(&graph);
        if (found == bodies.end()) return false;

        // The instruction body owns the entire calling convention, including
        // the return. A generated prologue would change its incoming registers.
        function.addFnAttr(llvm::Attribute::Naked);
        function.addFnAttr(llvm::Attribute::NoInline);
        function.addFnAttr(llvm::Attribute::NoUnwind);
        builder.SetInsertPoint(llvm::BasicBlock::Create(builder.getContext(), "entry", &function));
        const auto& code = sequences.at(found->second);
        if (code.alignment > 1) function.setAlignment(llvm::Align(code.alignment));
        const auto it = callbacks.find(function.getName().str());
        emit_sequence(builder, code, it == callbacks.end() ? std::span<const symbol_id>{} : std::span<const symbol_id>{it->second});
        builder.CreateUnreachable();
        return true;
    }

    void native_assembly::prepare_caller(llvm::IRBuilder<>& builder, const control_flow_graph& graph) const {
        if (!native_callers.contains(&graph)) return;
        auto& function = *builder.GetInsertBlock()->getParent();
        // A raw push or call can use storage below the current stack pointer.
        function.addFnAttr(llvm::Attribute::NoRedZone);

        // An instruction can observe earlier exceptions or change the mode
        // for later arithmetic. A memory clobber alone cannot order FP math.
        builder.setIsFPConstrained(true);
        builder.setDefaultConstrainedExcept(llvm::fp::ebStrict);
        builder.setDefaultConstrainedRounding(llvm::RoundingMode::Dynamic);
        builder.setConstrainedFPFunctionAttr();
    }

    void finalize_native_assembly(llvm::Module& module) {
        // ABI lowering copies declaration attributes to call sites. Denormal
        // modes belong only on definitions, after those calls have been built.
        for (auto& function : module) {
            // LLVM wraps a leading '$' in parentheses when printing a symbol
            // operand. Give only local assembly targets a neutral prefix.
            if (function.hasLocalLinkage() && function.getName().starts_with("$") && llvm::any_of(function.users(), [](const llvm::User* user) {
                const auto* call = llvm::dyn_cast<llvm::CallBase>(user);
                return call && call->isInlineAsm();
            })) function.setName(".jvav." + function.getName());
            if (function.isDeclaration() || !function.hasFnAttribute(llvm::Attribute::StrictFP)) continue;
#if LLVM_VERSION_MAJOR >= 23
            llvm::AttrBuilder attributes(function.getContext());
            attributes.addDenormalFPEnvAttr(llvm::DenormalMode::getDynamic());
            function.addFnAttrs(attributes);
#else
            function.addFnAttr("denormal-fp-math", "dynamic,dynamic");
#endif
            for (auto& item : llvm::instructions(function)) {
                if (auto* call = llvm::dyn_cast<llvm::CallBase>(&item)) call->addFnAttr(llvm::Attribute::StrictFP);
            }
        }
    }

    bool native_assembly::emit(llvm::IRBuilder<>& builder, const assembly_expression& expression) const {
        const auto& code = sequences.at(&expression);
        emit_sequence(builder, code, {});
        return code.recoverable;
    }

    void native_assembly::emit_sequence(llvm::IRBuilder<>& builder, const sequence& code, std::span<const symbol_id> targets) const {
        auto& function = *builder.GetInsertBlock()->getParent();
        const auto& flags = code.features.empty() ? feature_flags : code.features;
        if (!flags.empty()) function.addFnAttr("target-features", flags);
        llvm::SmallVector<llvm::Value*, 4> arguments;
        llvm::SmallVector<llvm::Type*, 4> types;
        for (auto index : code.callback_indices) {
            if (index >= targets.size()) throw std::logic_error("missing native callback specialization");
            auto& callee = declare_function(*function.getParent(), context, targets[index], 0);
            arguments.push_back(&callee);
            types.push_back(callee.getType());
        }
        auto* signature = llvm::FunctionType::get(builder.getVoidTy(), types, false);
        const auto dialect = code.intel ? llvm::InlineAsm::AD_Intel : llvm::InlineAsm::AD_ATT;
        auto* instruction = llvm::InlineAsm::get(signature, code.text, code.constraints, true, code.calls, dialect);
        auto* call = builder.CreateCall(signature, instruction, arguments);
        llvm::SmallVector<llvm::Metadata*, 8> lines;
        // LLVM puts an .intel_syntax directive on the first line.
        if (dialect == llvm::InlineAsm::AD_Intel) lines.push_back(llvm::ConstantAsMetadata::get(builder.getInt32(code.lines.front())));
        for (const auto cookie : code.lines) lines.push_back(llvm::ConstantAsMetadata::get(builder.getInt32(cookie)));
        call->setMetadata("srcloc", llvm::MDNode::get(builder.getContext(), lines));
    }

    // Put a stack-neutral leaf in the protected island itself. A table
    // entry at the call instruction could never match a fault in the callee.
    bool native_assembly::inline_fault_leaf(llvm::CallInst& call, const assembly_expression& expression) const {
        const auto& code = sequences.at(&expression);
        if (code.leaf_clobbers.empty()) return false;
        const bool arm = expression.target == instruction_set::aarch64;
        constexpr const char* sysv[] = {"rdi", "rsi", "rdx", "rcx", "r8", "r9"};
        constexpr const char* uefi[] = {"rcx", "rdx", "r8", "r9"};
        const bool firmware = llvm::Triple(call.getModule()->getTargetTriple()).isUEFI();
        auto scalar = [](llvm::Type* t) { return t->isPointerTy() || (t->isIntegerTy() && t->getIntegerBitWidth() <= 64); };
        if (call.arg_size() > (arm ? 8 : firmware ? std::size(uefi) : std::size(sysv))) return false;
        std::string constraints;
        auto clobbers = code.leaf_clobbers;
        auto use = [&](const std::string& name) {
            const auto reg = "{" + name + "}";
            if (auto i = clobbers.find(",~" + reg); i != std::string::npos) clobbers.erase(i, reg.size() + 2);
            constraints += reg + ",";
        };
        if (!call.getType()->isVoidTy()) {
            if (!scalar(call.getType())) return false;
            constraints = "=";
            use(arm ? "x0" : "rax");
        }
        for (unsigned i = 0; i < call.arg_size(); ++i) {
            if (!scalar(call.getArgOperand(i)->getType())) return false;
            use(arm ? "x" + std::to_string(i) : firmware ? uefi[i] : sysv[i]);
        }
        auto dialect = code.intel ? llvm::InlineAsm::AD_Intel : llvm::InlineAsm::AD_ATT;
        auto* op = llvm::InlineAsm::get(call.getFunctionType(), llvm::StringRef(code.text).drop_back(4), constraints + clobbers, true, false, dialect);
        call.setCalledOperand(op);
        call.setAttributes({});
        return true;
    }

    const native_assembly::location* native_assembly::locate(std::uint64_t cookie) const {
        return cookie && cookie <= locations.size() ? &locations[cookie - 1] : nullptr;
    }
} // namespace mamba::codegen
