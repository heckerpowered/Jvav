#include <code_generation/llvm/x86.h>

#include <algorithm>

namespace mamba::codegen::x86 {
    bool prefix(std::string_view name) {
        return name == "lock" || name == "rep" || name == "repe" || name == "repz" || name == "repne" || name == "repnz";
    }

    bool accepts_prefix(std::string_view prefix, const assembly_instruction& next) {
        const auto& name = next.mnemonic;
        if (prefix == "lock") {
            static constexpr std::string_view operations[] = {
                "adc", "add", "and", "btc", "btr", "bts", "cmpxchg", "cmpxchg8b", "cmpxchg16b",
                "dec", "inc", "neg", "not", "or", "sbb", "sub", "xadd", "xchg", "xor"
            };
            return std::ranges::contains(operations, name) && !next.operands.empty() && next.operands.front().contains('[');
        }
        if (!next.operands.empty()) return false;
        if (prefix == "rep" && name == "nop") return true;
        if (name.empty() || !std::string_view("bwdq").contains(name.back())) return false;
        const auto operation = std::string_view(name).substr(0, name.size() - 1);
        if (operation == "cmps" || operation == "scas") return true;
        return prefix == "rep" && (operation == "movs" || operation == "stos" || operation == "lods" || operation == "ins" || operation == "outs");
    }

    namespace {
        std::string intel_operand(std::string_view operand) {
            static constexpr std::string_view sizes[] = { "byte", "word", "dword", "qword", "tbyte", "xmmword", "ymmword", "zmmword" };
            for (const auto size : sizes) {
                if (!operand.starts_with(size)) continue;
                auto address = operand.substr(size.size());
                if (address.starts_with("([")) {
                    const auto end = address.find("])");
                    if (end == address.npos) break;
                    // Keep an EVEX mask or broadcast after the address.
                    return std::string(size) + " ptr " + std::string(address.substr(1, end)) + std::string(address.substr(end + 2));
                }
                if (address.starts_with('[')) return std::string(size) + " ptr " + std::string(address);
            }
            return std::string(operand);
        }

        // Choose the dialect by spelling, never by retrying after a rejected
        // operand. The same text can denote a different operation in AT&T.
        bool att_spelling(std::string_view name) {
            if (name.starts_with("vgatherpf") || name.starts_with("vscatterpf")) return true;
            const auto base = name.substr(0, name.size() - 1);
            if (name.starts_with("cmov") || name.starts_with("cfcmov"))
                return std::string_view("wlq").contains(name.back()) && find_opcode(instruction_set::x86_64, base);
            static constexpr std::string_view vector_operations[] = {
                "vcvtdq2ph", "vcvtpd2dq", "vcvtpd2ph", "vcvtpd2ps", "vcvtpd2udq", "vcvtps2phx",
                "vcvtqq2ph", "vcvtqq2ps", "vcvtsi2sd", "vcvtsi2sh", "vcvtsi2ss", "vcvttpd2dq", "vcvttpd2dqs",
                "vcvttpd2udq", "vcvttpd2udqs", "vcvtudq2ph", "vcvtuqq2ph", "vcvtuqq2ps", "vcvtusi2sd",
                "vcvtusi2sh", "vcvtusi2ss", "vfpclassbf16", "vfpclasspd", "vfpclassph", "vfpclassps"
            };
            if (std::string_view("xyzlq").contains(name.back()) && std::ranges::contains(vector_operations, base)) return true;
            static constexpr std::string_view aliases[] = {
                "fcmova", "fcmovae", "fcmovna", "fcmovnae", "fcmovz", "fildq", "fistpq", "fisttpq",
                "fldcww", "fnstcww", "fnstsww", "fxrstorq", "fxsaveq", "leaveq", "lret", "salb", "sall", "salq", "salw",
                "smovb", "smovl", "smovq", "smovw", "ud2a", "ud2bl", "ud2bq", "ud2bw", "verrw",
                "xrstorq", "xrstorsq", "xsavecq", "xsaveoptq", "xsaveq", "xsavesq"
            };
            return std::ranges::contains(aliases, name);
        }

        bool integer(std::string_view text) {
            if (text.starts_with('-')) text.remove_prefix(1);
            if (text.starts_with("0x") || text.starts_with("0X")) {
                text.remove_prefix(2);
                return !text.empty() && text.find_first_not_of("0123456789abcdefABCDEF") == text.npos;
            }
            return !text.empty() && text.find_first_not_of("0123456789") == text.npos;
        }

        // Width is already specified by the instruction alias. An untyped
        // address such as [rdi+ymm2*4-8] becomes -8(%rdi,%ymm2,4).
        std::optional<std::string> att_address(std::string_view address) {
            std::string base, index, scale, displacement;
            while (!address.empty()) {
                const auto end = address.find_first_of("+-", 1);
                auto term = address.substr(0, end);
                if (term.starts_with('+')) term.remove_prefix(1);
                if (integer(term)) {
                    if (!displacement.empty()) return {};
                    displacement = term;
                } else {
                    const auto product = term.find('*');
                    const auto reg = term.substr(0, product);
                    if (!find_register(instruction_set::x86_64, reg)) return {};
                    const bool scaled = product != term.npos;
                    if (scaled || reg.contains("mm") || !base.empty()) {
                        if (!index.empty()) return {};
                        index = ",%" + std::string(reg);
                        if (scaled) {
                            const auto factor = term.substr(product + 1);
                            if (!integer(factor)) return {};
                            scale = "," + std::string(factor);
                        }
                    } else {
                        base = "%" + std::string(reg);
                    }
                }
                if (end == address.npos) break;
                address.remove_prefix(end);
            }
            if (base.empty() && index.empty()) return {};
            return displacement + "(" + base + index + scale + ")";
        }

        std::optional<std::string> att_operand(std::string_view argument) {
            const auto value = argument.substr(0, argument.find('{'));
            auto qualifiers = argument.substr(value.size());
            std::string text;
            if (value.starts_with('[') && value.ends_with(']')) {
                auto address = att_address(value.substr(1, value.size() - 2));
                if (!address) return {};
                text = *address;
            } else if (integer(value)) {
                text = "$" + std::string(value);
            } else if (find_register(instruction_set::x86_64, value) || (value.starts_with("st(") && value.ends_with(')'))) {
                text = "%" + std::string(value);
            } else {
                return {};
            }
            while (!qualifiers.empty()) {
                const auto close = qualifiers.find('}');
                if (!qualifiers.starts_with('{') || close == qualifiers.npos) return {};
                const auto attribute = qualifiers.substr(1, close - 1);
                text += attribute.starts_with('k') ? " {%" : " {";
                text += attribute;
                text += '}';
                qualifiers.remove_prefix(close + 1);
            }
            return text;
        }
    } // namespace

    std::optional<statement> render(const assembly_instruction& op, const std::map<std::string_view, std::string>& labels) {
        statement result{ op.mnemonic, att_spelling(op.mnemonic) };
        if (result.att_syntax) {
            for (std::size_t i = op.operands.size(); i; --i) {
                const auto operand = att_operand(op.operands[i - 1]);
                if (!operand) return {};
                result.text += i == op.operands.size() ? " " : ", ";
                result.text += *operand;
            }
            return result;
        }

        auto operands = std::span(op.operands);
        if (!operands.empty() && (op.mnemonic.starts_with("ccmp") || op.mnemonic.starts_with("ctest"))) {
            const auto& flags = operands.front();
            if (flags.starts_with("dfv(") && flags.ends_with(')')) {
                result.text += " {dfv=" + flags.substr(4, flags.size() - 5) + "}";
                operands = operands.subspan(1);
            }
        }
        // A bare Intel symbol in a data operand may become an absolute
        // memory access. Only direct control transfers consume label names.
        const bool branch = op.mnemonic.starts_with('j') || op.mnemonic.starts_with("loop") ||
                            op.mnemonic == "call" || op.mnemonic == "xbegin";
        for (std::size_t j = 0; j < operands.size(); ++j) {
            result.text += j == 0 ? " " : ", ";
            const auto& arg = operands[j];
            if (branch && labels.contains(arg)) {
                result.text += labels.at(arg);
            } else {
                auto operand = intel_operand(arg);
                if (const auto start = operand.find("[rip+"); start != operand.npos && operand.ends_with(']')) {
                    const auto name = operand.substr(start + 5, operand.size() - start - 6);
                    if (const auto label = labels.find(name); label != labels.end())
                        operand.replace(start + 5, name.size(), label->second);
                }
                result.text += operand;
            }
        }
        return result;
    }
} // namespace mamba::codegen::x86
