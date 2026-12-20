#include <code_analysis/binding/namespaces.h>

#include <algorithm>
#include <limits>

namespace mamba {
    std::string path_name(std::string_view spelling) {
        // Template arguments may contain quoted spaces and escaped quotes.
        std::string result;
        result.reserve(spelling.size());
        std::size_t argument_start = 0;
        char quote = 0;
        for (std::size_t i = 0; i < spelling.size(); ++i) {
            const auto ch = spelling[i];
            if (quote) {
                result += ch;
                if (ch == quote) quote = 0;
                else if (ch == '\\' && i + 1 < spelling.size()) result += spelling[++i];
                continue;
            }
            if (ch == '"' || ch == '\'') quote = ch;
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
                result += ch;
                if (ch == '<' || ch == ',') argument_start = result.size();
            } else {
                // Keep an access modifier distinct from an identifier such as viewpoint.
                const auto word = std::string_view(result).substr(argument_start);
                if (word == "view" || word == "mut" || word == "volatile") {
                    result += ' ';
                    argument_start = result.size();
                }
            }
        }
        return result;
    }

    std::string qualify(std::string_view space, std::string_view name) {
        if (space.empty()) return std::string(name);
        return std::string(space).append(".").append(name);
    }

    std::string_view short_name(std::string_view name) {
        return name.substr(name.rfind('.') + 1);
    }

    std::string cpp_import_name(std::string_view path) {
        if (!path.contains('.')) return std::string(path);
        std::string name = "_cpp_path_";
        for (const char c : path) {
            if (c == '.') name += "_n";
            else if (c == '_') name += "__";
            else name += c;
        }
        return name;
    }

    std::string cpp_import_spelling(std::string_view local) {
        constexpr std::string_view prefix = "_cpp_path_";
        if (!local.starts_with(prefix)) return std::string(local);
        std::string name;
        for (std::size_t i = prefix.size(); i < local.size(); ++i) {
            if (local[i] == '_' && i + 1 < local.size()) name += local[++i] == 'n' ? '.' : '_';
            else name += local[i];
        }
        return name;
    }

    std::string_view namespace_scope::imported_namespace(std::string_view qualifier, bool& ambiguous) const {
        std::string_view result;
        for (const auto& imported : imports) {
            if (short_name(imported) != qualifier) continue;
            if (!result.empty() && imported != result) {
                ambiguous = true;
                return {};
            }
            result = imported;
        }
        return result;
    }

    void declaration_index::collect(std::size_t index, std::string_view source, const syntax_tree& tree, pending_types& pending) {
        if (pending.scopes.size() <= index) pending.scopes.resize(index + 1);
        auto& scope = pending.scopes[index];
        scope.file_index = index;
        auto& space = scope.name;
        const auto spelling = [&](source_span span) { return path_name(span.text(source)); };
        for (const auto& type : tree.function_types) {
            auto& ref = pending.function_types.emplace_back(index, spelling(type.span), type.abi,
                std::vector<std::string>{}, spelling(type.result));
            for (auto parameter : type.parameters) ref.parameters.push_back(spelling(parameter));
        }
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            const auto& value = tree[node].value;
            if (const auto* fn = std::get_if<function_declaration>(&value)) {
                // A local can infer a callback type from a bare function name.
                if (!fn->patterns.empty() || fn->has_receiver() || !fn->machine_target.empty() || fn->template_origin) continue;
                const auto abi = fn->external() ? fn->external()->abi : external_abi::c;
                auto& ref = pending.functions.emplace_back(index, std::string{}, abi,
                    std::vector<std::string>{}, fn->return_type ? spelling(*fn->return_type) : "void");
                for (const auto& parameter : fn->parameters) ref.parameters.push_back(spelling(parameter.type));
                continue;
            }
            if (const auto* directive = std::get_if<namespace_directive>(&value)) {
                if (!directive->is_import) {
                    space = path_name(directive->name.text(source));
                    if (!space.empty()) namespaces.insert(space);
                } else scope.imports.push_back(path_name(directive->name.text(source)));
                continue;
            }
            if (const auto* decl = std::get_if<scalar_declaration>(&value); decl && decl->name.length) {
                auto name = qualify(space, decl->name.text(source));
                const auto target = path_name(decl->base.text(source));
                const auto base = lookup_type(target);
                if (!types.emplace(name, base).second) continue;
                if (base == type_symbol::error && decl->kind == scalar_kind::alias)
                    pending.aliases.emplace(scalars.size(), pending_types::reference{ index, target });
                scalar_names.emplace(name, scalars.size());
                scalars.push_back({ std::move(name), base, decl->kind, decl->lower, decl->upper, index, node.index });
                continue;
            }
            if (const auto* record = std::get_if<native_type_declaration>(&value); record && record->name.length) {
                if (!record->patterns.empty()) continue;
                auto name = qualify(space, record->name.text(source));
                const auto base = record->is_class ? first_class_type : first_struct_type;
                const auto type = static_cast<type_symbol>(base + native_types.size());
                const auto [position, inserted] = types.emplace(name, type);
                auto slot = native_types.size();
                if (inserted) {
                    native_types.emplace_back(native_type{ std::move(name), index, node.index, {} });
                } else {
                    // Complete the original symbol so earlier pointers retain their identity.
                    if (base != first_struct_type || record->is_union || !record->fields || !incomplete(position->second)) continue;
                    slot = static_cast<std::size_t>(position->second) - first_struct_type;
                    native_types[slot].file_index = index;
                    native_types[slot].node_index = node.index;
                }
                auto& entry = native_types[slot];
                entry.incomplete = record->forward_declaration();
                entry.opaque_class = record->is_class && !record->fields;
                entry.is_union = record->is_union;
                entry.implicit_copy = record->implicit_copy;
                entry.alignment = record->alignment;
                entry.packing = record->packing;
                if (record->fields) {
                    for (const auto& field : *record->fields) {
                        const auto target = path_name(field.type.text(source));
                        const auto item = lookup_type(target);
                        if (!record->is_class && item == type_symbol::error)
                            pending.fields.emplace(std::pair{ slot, entry.fields.size() }, pending_types::reference{ index, target });
                        entry.fields.emplace_back(field.name.text(source), item);
                        entry.access.push_back(field.access);
                    }
                }
                continue;
            }
            const auto* decl = std::get_if<enum_declaration>(&value);
            if (!decl || !decl->name.length) continue;
            auto name = qualify(space, decl->name.text(source));
            const auto type = static_cast<type_symbol>(first_enum_type + enums.size());
            if (!types.emplace(name, type).second) continue;
            const auto base = enums.empty() ? 1 : enums.back().first_exception + static_cast<std::int32_t>(enums.back().members.size());
            auto& entry = enums.emplace_back(enumeration{ std::move(name), {}, index, node.index, base });
            for (const auto span : decl->members) entry.members.emplace_back(span.text(source));
        }
    }

    void declaration_index::resolve_types(pending_types& pending) {
        resolve_signatures_and_aliases(pending);
        for (const auto& [position, ref] : pending.fields) {
            const auto& scope = pending.scopes[ref.file_index];
            if (scalar(scope, ref.target)) continue;
            bool ambiguous = false;
            const auto field = resolve(scope, ref.target, ambiguous);
            if (native_field_type(field)) {
                auto& record = native_types[position.first];
                record.fields[position.second].second = field;
                if (read_only_alias(scope, ref.target)) record.access[position.second] = field_access::val;
            }
        }
        resolve_record_layouts();
    }

    void declaration_index::resolve_record_layouts() {
        // Only by-value uses need a complete definition. A pointer can name
        // its own record, whereas an array of that record cannot.
        std::vector<std::vector<std::size_t>> users(native_types.size());
        std::vector<std::size_t> dependencies(native_types.size());
        std::vector<std::size_t> ready;
        // Named records can include specializations that have no entry in
        // the namespace table. Visit them through their enclosing fields.
        std::vector<bool> seen(native_types.size());
        std::vector<std::size_t> pending;
        auto include = [&](type_symbol type) {
            const auto i = static_cast<std::size_t>(type) - first_struct_type;
            if (!seen[i]) pending.push_back(i);
            seen[i] = true;
            return i;
        };
        for (const auto& [name, type] : types) if (is_struct_type(type)) include(type);
        while (!pending.empty()) {
            const auto i = pending.back();
            pending.pop_back();
            for (const auto& [name, field] : native_types[i].fields) {
                const auto element = is_fixed_array(field) ? fixed_element(field) : field;
                if (!is_struct_type(element)) continue;
                users[include(element)].push_back(i);
                ++dependencies[i];
            }
            if (!dependencies[i]) ready.push_back(i);
        }
        while (!ready.empty()) {
            const auto i = ready.back();
            ready.pop_back();
            auto& record = native_types[i];
            // Template specializations are resolved after ordinary records.
            const bool complete = std::ranges::all_of(record.fields, [&](const auto& member) {
                const auto type = member.second;
                const auto element = is_fixed_array(type) ? fixed_element(type) : type;
                return native_field_type(type) && (!is_struct_type(element) || native_definition(element).layout.size);
            });
            if (complete && !record.fields.empty() && !record.layout.size) {
                record.layout = layout_of(static_cast<type_symbol>(first_struct_type + i));
                // A stateless method receiver has no stored fields, but still
                // has a nominal type. It cannot be used as a sized element.
                record.invalid_layout = !record.layout.size && (!record.fields.empty() || record.is_union);
            }
            for (const auto user : users[i]) {
                native_types[user].invalid_layout |= record.invalid_layout;
                if (!--dependencies[user]) ready.push_back(user);
            }
        }
        // A remaining edge reaches a cycle. Break it before recovery passes
        // inspect the fields of an invalid declaration.
        for (std::size_t i = 0; i < native_types.size(); ++i) {
            if (!dependencies[i]) continue;
            auto& record = native_types[i];
            record.recursive = true;
            for (auto& [name, field] : record.fields) {
                const auto element = is_fixed_array(field) ? fixed_element(field) : field;
                if (is_struct_type(element) && dependencies[static_cast<std::size_t>(element) - first_struct_type])
                    field = type_symbol::error;
            }
        }
    }

    type_symbol storage_type(std::string_view name, const std::function<type_symbol(std::string_view)>& resolve_base) {
        // The declaration or template argument owns the outer slot's access.
        // Reading the slot still produces a copyable pointer value.
        if (read_only_pointer(name)) name.remove_suffix(4);
        if (name.ends_with(']')) {
            const auto bracket = name.rfind('[');
            if (bracket == name.npos) return type_symbol::error;
            if (read_only_pointer(name.substr(0, bracket))) return type_symbol::error;
            const auto element = storage_type(name.substr(0, bracket), resolve_base);
            std::size_t count = 0;
            const auto end = name.data() + name.size() - 1;
            const auto parsed = std::from_chars(name.data() + bracket + 1, end, count);
            if (!native_field_type(element) || is_fixed_array(element) || parsed.ec != std::errc{} || parsed.ptr != end) return type_symbol::error;
            return fixed_array_of(element, count);
        }
        if (!name.ends_with('*')) return resolve_base(name);
        type_symbol type = type_symbol::error;
        while (!name.empty()) {
            unsigned cv = 0;
            while (name.starts_with("view ") || name.starts_with("volatile ") ||
                   (type != type_symbol::error && (name.starts_with("view") || name.starts_with("volatile")))) {
                const unsigned bit = name.starts_with("view") ? 1 : 2;
                if (cv & bit) return type_symbol::error;
                cv |= bit;
                name.remove_prefix(bit == 1 ? 4 : 8);
                if (name.starts_with(' ')) name.remove_prefix(1);
            }
            const auto star = name.find('*', name.rfind('>') + 1);
            if (star == name.npos) return type_symbol::error;
            if (type == type_symbol::error) type = resolve_base(name.substr(0, star));
            else if (star != 0) return type_symbol::error;
            type = pointer_to(type, cv);
            if (type == type_symbol::error) return type;
            name.remove_prefix(star + 1);
        }
        return type;
    }

    std::optional<std::size_t> declaration_index::scalar(const namespace_scope& scope, std::string_view name) const {
        const auto id = named_type(scope, name);
        if (id && scalars[*id].kind == scalar_kind::alias) return scalars[*id].alias_of;
        return id;
    }

    std::optional<std::size_t> declaration_index::named_type(const namespace_scope& scope, std::string_view name) const {
        if (scalars.empty()) return {};
        bool ambiguous = false;
        const auto found = scope.lookup(types, name, ambiguous);
        if (found == types.end()) return {};
        const auto entry = scalar_names.find(found->first);
        if (entry == scalar_names.end()) return {};
        return entry->second;
    }

    bool declaration_index::read_only_alias(const namespace_scope& scope, std::string_view name) const {
        const auto id = named_type(scope, name);
        return id && scalars[*id].read_only;
    }

    type_symbol declaration_index::resolve(const namespace_scope& scope, std::string_view name, bool& ambiguous) const {
        if (function_type_spelling(name)) {
            const auto found = written_signatures.find({ scope.file_index, std::string(name) });
            return found == written_signatures.end() ? type_symbol::error : found->second;
        }
        if (name.ends_with('?') && scalar(scope, name.substr(0, name.size() - 1))) return type_symbol::error;
        if (name.ends_with('?')) return optional_of(resolve(scope, name.substr(0, name.size() - 1), ambiguous));
        // When an alias denotes a read-only pointer slot, another '*' must
        // preserve that permission on the inner slot.
        if (const auto star = name.find('*'); star != name.npos && read_only_alias(scope, name.substr(0, star)))
            return resolve(scope, "view " + std::string(name), ambiguous);
        return storage_type(name, [&](std::string_view base) {
            const auto builtin = lookup_type(base);
            if (builtin != type_symbol::error) return builtin;
            if (base != name && scalar(scope, base)) return type_symbol::error;
            if (name.ends_with(']') && !name.contains('*') && read_only_alias(scope, base)) return type_symbol::error;
            const auto found = scope.lookup(types, base, ambiguous);
            return found == types.end() ? type_symbol::error : found->second;
        });
    }

    const enumeration& declaration_index::definition(type_symbol type) const {
        return enums.at(static_cast<std::size_t>(type) - first_enum_type);
    }

    const native_type& declaration_index::native_definition(type_symbol type) const {
        const auto base = is_class_type(type) ? first_class_type : first_struct_type;
        return native_types.at(static_cast<std::size_t>(type) - base);
    }

    bool declaration_index::borrows_region(type_symbol owner, type_symbol field) const {
        if (!is_class_type(owner) || span_pointer(field) == type_symbol::error) return false;
        return std::ranges::any_of(native_definition(owner).fields, [&](const auto& member) {
            return is_class_type(member.second) && native_definition(member.second).opaque_class;
        });
    }

    bool declaration_index::has_mutable_fields(type_symbol type) const {
        if (is_fixed_array(type)) type = fixed_element(type);
        if (!is_struct_type(type)) return false;
        const auto& record = native_definition(type);
        if (std::ranges::contains(record.access, field_access::mut_var)) return true;
        return std::ranges::any_of(record.fields, [&](const auto& field) { return has_mutable_fields(field.second); });
    }

    storage_layout declaration_index::layout_of(type_symbol type) const {
        // Keep byte offsets and the corresponding backend bit counts in range.
        constexpr auto max_size = std::numeric_limits<std::size_t>::max() / 8;
        if (is_fixed_array(type)) {
            const auto element = layout_of(fixed_element(type));
            if (!element.size || fixed_length(type) > max_size / element.size) return {};
            return { element.size * fixed_length(type), element.alignment, {}, element.explicit_padding };
        }
        if (!is_struct_type(type)) {
            if (type == type_symbol::boolean) return { 1, 1 };
            if (is_enum_type(type)) return { 4, 4 };
            if (is_pointer(type) || is_function_pointer(type)) return { sizeof(void*), alignof(void*) };
            if (type == type_symbol::real) return { sizeof(double), alignof(double) };
            if (!has_layout(type)) return {};
            return { stride(type), integer_alignment(type) };
        }
        const auto& record = native_definition(type);
        if (record.incomplete || record.recursive || record.invalid_layout) return {};
        if (record.layout.size) return record.layout;
        auto align = [](std::size_t offset, std::size_t alignment) {
            return (offset + alignment - 1) & ~(alignment - 1);
        };
        storage_layout result;
        result.explicit_padding = record.is_union || record.packing || record.alignment;
        for (const auto& field : record.fields) {
            const auto item = layout_of(field.second);
            if (!item.size) return {};
            const auto alignment = record.packing ? std::min(item.alignment, record.packing) : item.alignment;
            result.alignment = std::max(result.alignment, alignment);
            result.explicit_padding |= item.explicit_padding;
            const auto offset = record.is_union ? 0 : align(result.size, alignment);
            if (offset > max_size - item.size) return {};
            result.offsets.push_back(offset);
            result.size = std::max(result.size, offset + item.size);
        }
        if (record.alignment && record.alignment < result.alignment) return {};
        result.alignment = std::max(result.alignment, record.alignment);
        result.size = align(result.size, result.alignment);
        if (result.size > max_size) return {};
        return result;
    }

    std::string declaration_index::spelling(type_symbol type) const {
        if (is_function_pointer(type)) {
            const auto& fn = signature(type);
            std::string text = fn.abi == external_abi::system ? "extern \"system\" (" : "(";
            for (const auto parameter : fn.parameters) {
                if (text.back() != '(') text += ", ";
                text += spelling(parameter);
            }
            return text + ") -> " + spelling(fn.result);
        }
        if (is_native_type(type)) return native_definition(type).name;
        if (type == type_symbol::null_pointer) return "nullptr";
        if (is_fixed_array(type)) return spelling(fixed_element(type)) + "[" + std::to_string(fixed_length(type)) + "]";
        if (is_pointer(type)) {
            std::string cv;
            if (points_to_const(type)) cv += "view ";
            if (points_to_volatile(type)) cv += "volatile ";
            const auto base = spelling(pointee(type));
            if (is_pointer(pointee(type)) && !cv.empty()) {
                cv.pop_back();
                return base + " " + cv + "*";
            }
            return cv + base + "*";
        }
        if (is_optional(type)) return spelling(element_type(type)) + "?";
        if (is_array_type(type)) return spelling(element_type(type)) + "[]";
        if (type == type_symbol::register_value) return "register";
        if (type == type_symbol::machine_operand) return "operand";
        if (is_enum_type(type)) return definition(type).name;
        for (const auto& builtin : builtin_types) {
            if (builtin.type == type) return std::string(builtin.name);
        }
        if (is_integer(type)) {
            return (is_unsigned_integer(type) ? "ubitint(" : "bitint(") + std::to_string(integer_width(type)) + ")";
        }
        return "<error>";
    }
} // namespace mamba
