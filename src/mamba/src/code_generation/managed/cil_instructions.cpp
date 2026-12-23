#include <code_generation/managed/instructions.h>
#include <messages.h>

#include <algorithm>

namespace mamba::managed::vm {
    namespace {
        using enum type_symbol;

        bool argument(std::string_view name) {
            return name.starts_with("ldarg") || name.starts_with("starg");
        }

        bool variable(std::string_view name) {
            return name.starts_with("ldloc") || name.starts_with("stloc");
        }

        bool compare(std::string_view name) {
            return name == "ceq" || name == "cgt" || name == "cgt.un" || name == "clt" || name == "clt.un";
        }

        bool binary_operator(std::string_view name) {
            return name == "add" || name == "sub" || name == "mul" || name == "div" || name == "rem" ||
                   name == "and" || name == "or" || name == "xor" || name == "div.un" || name == "rem.un" ||
                   name.starts_with("add.ovf") || name.starts_with("sub.ovf") || name.starts_with("mul.ovf");
        }

        bool array_operation(std::string_view name) {
            return name == "ldelem" || name == "stelem" || name.starts_with("ldelem.") || name.starts_with("stelem.");
        }

        bool matches_element(std::string_view suffix, metadata_type type) {
            if (type.reference()) return suffix == "ref";
            if (type.type == single) return suffix == "r4";
            if (type.scalar == metadata_type::primitive::native_integer) return suffix == "i";
            const auto element = type.type;
            if (element == real) return suffix == "r8";
            if (element == boolean) return suffix == "i1" || suffix == "u1";
            const auto bits = is_enum_type(element) ? 32 : integer_width(element);
            if (bits <= 8) return suffix == "i1" || suffix == "u1";
            if (bits <= 16) return suffix == "i2" || suffix == "u2";
            if (bits <= 32) return suffix == "i4" || suffix == "u4";
            return suffix == "i8";
        }

        // Expanding a frame transfer into a caller would discard the caller's
        // pending operands or pass the caller's parameters to the next method.
        void require_frame(const environment& env, const assembly_instruction& source) {
            if (env.body.inlining == inline_policy::required) env.reject(source, msg::managed_opcode);
            env.body.inlining = inline_policy::none;
        }
    }

    void bind_prefixes(const environment& env, std::span<operation> code) {
        for (std::size_t i = 0; i < code.size(); ++i) {
            const auto& source = code[i].source;
            if (!code[i].description || code[i].description->kind != "Prefix") continue;
            auto reject = [&] { env.reject(source, msg::managed_operand); };
            if (i + 1 == code.size()) reject();
            if (source.mnemonic == "tail.") {
                auto& next = code[i + 1];
                if (next.source.mnemonic != "call" && next.source.mnemonic != "calli") reject();
                if (i + 2 >= code.size() || code[i + 2].source.mnemonic != "ret") reject();
                require_frame(env, source);
                next.tail_call = true;
                continue;
            }
            if (source.mnemonic == "readonly.") {
                if (code[i + 1].source.mnemonic != "ldelema") reject();
                code[i + 1].readonly_address = true;
                continue;
            }
            if (source.mnemonic != "unaligned." && source.mnemonic != "volatile.") env.reject(source, msg::managed_opcode);
            // Either order is permitted, but a label cannot enter between
            // prefixes, or between a prefix and its memory instruction.
            const auto& next = code[i + 1].source.mnemonic;
            const bool combined = (source.mnemonic == "unaligned." && next == "volatile.") ||
                                  (source.mnemonic == "volatile." && next == "unaligned.");
            if (combined) ++i;
            if (i + 1 == code.size()) reject();
            const auto& name = code[i + 1].source.mnemonic;
            if (!combined && source.mnemonic == "volatile." && (name == "ldsfld" || name == "stsfld")) continue;
            if (!name.starts_with("ldind.") && !name.starts_with("stind.") && name != "ldobj" && name != "stobj") reject();
        }
    }

    void binder::bind_token() {
        arity(1);
        if (args[0].contains('[') || args[0] == "System.Single" || args[0] == "System.IntPtr") {
            op.encoded.operand = type(args[0]);
            return;
        }
        const auto& scope = env.file.source.scope;
        bool ambiguous = false;
        const auto method = scope.lookup_function(env.context.functions, args[0], ambiguous);
        const auto type = env.context.declarations.resolve(scope, args[0], ambiguous);
        const auto variable = std::ranges::find_if(env.globals, [&](const auto& entry) {
            return env.file.source.symbols.at(entry.first).name == args[0];
        });
        const auto matches = (method != env.context.functions.end()) + (type != error) + (variable != env.globals.end());
        if (ambiguous || matches != 1) reject(msg::managed_operand);
        if (type != error) op.encoded.operand = this->type(args[0]);
        else if (variable != env.globals.end()) op.encoded.operand = member_operand{ member_kind::field, variable->second };
        else op.encoded.operand = member_operand{ member_kind::method, call().index };
    }

    void binder::bind_cil() {
        const auto& row = *op.description;
        if (argument(name) || variable(name)) {
            const bool implicit = row.operands == "-";
            arity(implicit ? 0 : 1);
            const auto slot = implicit ? name.substr(name.size() - 1) : std::string_view(args.front());
            const bool address = name.starts_with("ldarga") || name.starts_with("ldloca");
            const auto access = address ? slot_access::address : name.starts_with("st") ? slot_access::store : slot_access::load;
            local(slot, argument(name) ? slot_space::arguments : slot_space::locals, access);
            return;
        }
        if (name == "ret") return finish();
        if (row.kind == "Prefix") {
            if (name != "unaligned.") return arity(0);
            arity(1);
            const auto alignment = integer(args[0], 32);
            if (alignment != 1 && alignment != 2 && alignment != 4) reject(msg::managed_operand);
            op.encoded.operand = immediate{ static_cast<std::uint64_t>(alignment), 1 };
            return;
        }
        if (name == "throw") {
            op.falls_through = false;
            return arity(0);
        }
        if (name == "ldtoken") return bind_token();
        if (name == "call" || name == "ldftn" || name == "calli" || name == "jmp") {
            if (name == "jmp") {
                require_frame(env, op.source);
                op.falls_through = false;
            }
            const auto target = call();
            if (name == "call" && !op.tail_call) op.lowered = target;
            else {
                op.lowered.type = target.type;
                op.encoded.operand = member_operand{ name == "calli" ? member_kind::signature : member_kind::method, target.index };
            }
            return;
        }
        if (name == "ldsfld" || name == "stsfld" || name == "ldsflda") {
            const auto target = field(name != "ldsfld");
            if (name == "ldsflda") {
                op.lowered.type = target.type;
                op.encoded.operand = member_operand{ member_kind::field, target.index };
            } else op.lowered = target;
            return;
        }
        if (name == "switch") {
            branch_table table;
            for (const auto& target : args) table.labels.push_back(label(target));
            op.encoded.operand = std::move(table);
            return;
        }
        if (name.starts_with("leave")) require_frame(env, op.source);
        if (row.operands.starts_with("offset:")) return branch(row.operands == "offset:i8" ? 1 : 4, row.flow == "Cond_Branch");
        if (name == "ldstr") {
            arity(1);
            op.encoded.operand = pool_literal{ literal(text(args[0])) };
            return;
        }
        if (name.starts_with("ldc.")) {
            if (row.operands == "-") return arity(0);
            arity(1);
            const unsigned width = name == "ldc.i4.s" ? 1 : name == "ldc.i4" || name == "ldc.r4" ? 4 : 8;
            const auto bits = name.starts_with("ldc.r") ? floating(args[0], width * 8) : static_cast<std::uint64_t>(integer(args[0], width * 8));
            op.encoded.operand = immediate{ bits, width };
            return;
        }
        if (name == "newarr" || name == "ldelem" || name == "stelem" || name == "ldelema" || name == "sizeof" ||
            name == "isinst" || name == "castclass" || name == "box" || name == "unbox" || name == "unbox.any" ||
            name == "ldobj" || name == "stobj" || name == "initobj" || name == "cpobj" || name == "mkrefany" || name == "refanyval") {
            arity(1);
            const auto target = type(args[0]);
            if (name == "castclass" && !target.reference()) reject(msg::managed_operand);
            if ((name == "box" || name == "unbox") && target.reference()) reject(msg::managed_operand);
            if (name == "newarr" && array_rank(target.type) == 255) reject(msg::managed_operand);
            op.encoded.operand = target;
            return;
        }
        if (name == "nop" || name == "break" || name == "dup" || name == "pop" || name == "ldnull" || name == "ldlen" || name == "refanytype" ||
            name == "neg" || name == "not" || name == "ckfinite" || name == "shl" || name == "shr" || name == "shr.un" ||
            name.starts_with("ldind.") || name.starts_with("stind.") || name.starts_with("conv.") ||
            binary_operator(name) || compare(name) || array_operation(name)) return arity(0);
        reject(msg::managed_opcode);
    }

    void verifier::verify_cil() {
        const auto& row = *op.description;
        if (name.starts_with("leave")) {
            stack.values.clear();
            stack.height = 0;
            return;
        }
        if (name == "nop" || name == "break" || row.kind == "Prefix" || row.flow == "Branch") return;
        if (name == "dup" || name == "pop") {
            const auto item = pop();
            if (name == "dup") { push(item); push(item); }
            return;
        }
        if (name == "ldnull") return push(kind::null_reference);
        if (name == "throw") return pop(kind::null_reference);
        if (name == "ldtoken") {
            const auto* member = std::get_if<member_operand>(&op.encoded.operand);
            if (!member) return push(kind::type_handle);
            return push(member->kind == member_kind::field ? kind::field_handle : kind::method_handle);
        }
        if (name == "mkrefany" || name == "refanyval") {
            const auto type = std::get<metadata_type>(op.encoded.operand);
            pop({ name == "mkrefany" ? kind::address : kind::typed_reference, type });
            return push({ name == "mkrefany" ? kind::typed_reference : kind::address, type });
        }
        if (name == "refanytype") {
            if (pop().category != kind::typed_reference) mismatch();
            return push(kind::type_handle);
        }
        if (name == "ldsflda") return push({ kind::address, op.lowered.type });
        if (name == "jmp") {
            if (!stack.values.empty()) mismatch();
            return;
        }
        if (name == "ldftn" || name == "calli" || op.tail_call) {
            const auto target = std::get<member_operand>(op.encoded.operand).index;
            const value pointer{ kind::method_pointer, void_type, target };
            if (name == "ldftn") return push(pointer);
            // Never interpret an integer as a callable address. The pointer
            // must originate from the very method named by this call site.
            if (name == "calli") pop(pointer);
            for (auto it = op.parameters.rbegin(); it != op.parameters.rend(); ++it) pop(*it);
            if (op.tail_call && !stack.values.empty()) mismatch();
            if (op.lowered.type != void_type) push(env.representation(op.lowered.type));
            return;
        }
        if (name == "ldstr") return push(env.representation(string));
        if (name.starts_with("ldc.i4") || name == "sizeof") return push(kind::i32);
        if (name == "ldc.i8") return push(kind::i64);
        // Both System.Single and System.Double use the CLI's F stack type.
        if (name == "ldc.r4" || name == "ldc.r8") return push(kind::f64);
        if (name == "switch") return pop(kind::i32);
        if (name.starts_with("brtrue") || name.starts_with("brfalse")) {
            const auto condition = pop();
            if (!condition.reference() && !condition.integral()) mismatch();
            return;
        }
        if (row.flow == "Cond_Branch" || compare(name)) {
            const auto right = pop();
            const auto left = pop();
            if (left.reference() && right.reference()) {
                const bool equality = name == "ceq" || name == "cgt.un" || name.starts_with("beq") || name.starts_with("bne.un");
                if (!equality) mismatch();
            } else if (left != right || !left.numeric()) mismatch();
            if (compare(name)) push(kind::i32);
            return;
        }
        if (name.starts_with("conv.")) {
            const auto source = pop();
            if (!source.numeric() || (name.ends_with(".un") && !source.integral())) mismatch();
            if (name.starts_with("conv.r")) return push(kind::f64);
            auto suffix = name.substr(name.starts_with("conv.ovf.") ? 9 : 5);
            if (suffix.ends_with(".un")) suffix.remove_suffix(3);
            if (suffix == "i" || suffix == "u") return push(kind::native_integer);
            return push(suffix == "i8" || suffix == "u8" ? kind::i64 : kind::i32);
        }
        if (name == "neg" || name == "not" || name == "ckfinite") {
            const auto item = pop();
            if (!item.numeric() || (name == "not" && !item.integral()) || (name == "ckfinite" && item.category != kind::f64)) mismatch();
            return push(item);
        }
        if (name == "shl" || name == "shr" || name == "shr.un") {
            const auto count = pop();
            const auto item = pop();
            if (!item.integral() || (count.category != kind::i32 && count.category != kind::native_integer)) mismatch();
            return push(item);
        }
        if (binary_operator(name)) {
            const auto right = pop();
            const auto left = pop();
            const bool integers = name == "and" || name == "or" || name == "xor" || name.contains('.');
            if (left != right || !left.numeric() || (integers && !left.integral())) mismatch();
            return push(left);
        }
        if (name == "box" || name == "unbox" || name == "unbox.any" || name == "isinst" || name == "castclass") {
            const auto target = std::get<metadata_type>(op.encoded.operand);
            if (name == "box") pop(env.representation(target));
            else pop(kind::reference);
            if (name == "unbox") return push({ kind::address, target });
            if (name == "unbox.any") return push(env.representation(target));
            return push({ kind::reference, target });
        }
        if (name == "initobj" || name == "ldobj" || name == "stobj" || name == "cpobj") {
            const auto target = std::get<metadata_type>(op.encoded.operand);
            auto read = [&] {
                const auto address = pop();
                if ((address.category != kind::address && address.category != kind::readonly_address) || address.type != target) mismatch();
            };
            if (name == "ldobj") {
                read();
                return push(env.representation(target));
            }
            if (name == "stobj") pop(env.representation(target));
            if (name == "cpobj") read();
            pop({ kind::address, target });
            return;
        }
        if (name.starts_with("ldind.") || name.starts_with("stind.")) {
            const auto stored = name.starts_with("stind.") ? std::optional{ pop() } : std::nullopt;
            const auto address = pop();
            if (address.category != kind::address && (stored || address.category != kind::readonly_address)) mismatch();
            if (!matches_element(name.substr(6), address.type)) mismatch();
            if (!stored) return push(env.representation(address.type));
            if (*stored != env.representation(address.type) && !(address.type.reference() && stored->category == kind::null_reference)) mismatch();
            return;
        }
        if (name == "ldlen") {
            array();
            return push(kind::native_integer);
        }
        if (name == "newarr" || name == "ldelema" || array_operation(name)) {
            const auto stored = name.starts_with("stelem") ? std::optional{ pop() } : std::nullopt;
            const auto index = pop();
            if (index.category != kind::i32 && index.category != kind::native_integer) mismatch();
            if (name == "newarr") return push(env.representation(std::get<metadata_type>(op.encoded.operand).array()));
            const auto element = array();
            if (const auto* type = std::get_if<metadata_type>(&op.encoded.operand)) {
                if (*type != element) mismatch();
            } else if (!matches_element(name.substr(7), element)) mismatch();
            if (name == "ldelema") return push({ op.readonly_address ? kind::readonly_address : kind::address, element });
            if (stored) {
                if (*stored != env.representation(element) && !(element.reference() && stored->category == kind::null_reference)) mismatch();
            } else push(env.representation(element));
            return;
        }
        env.reject(op.source, msg::managed_opcode);
    }
} // namespace mamba::managed::vm
