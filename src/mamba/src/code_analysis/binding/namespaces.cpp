#include <code_analysis/binding/namespaces.h>

#include <algorithm>
#include <limits>
#include <iterator>
#include <unordered_map>

namespace mamba {
    // A generated receiver applies the owner's parameters. Variance, type
    // annotations on values and defaults belong only to the declaration.
    std::string applied_type_name(source_span name, std::span<const template_pattern> patterns, std::string_view source) {
        std::string result(name.text(source));
        if (patterns.empty()) return result;
        result += '<';
        for (const auto& pattern : patterns) {
            if (result.back() != '<') result += ',';
            result += path_name(pattern.spelling.text(source));
        }
        return result + '>';
    }

    std::string path_name(std::string_view spelling) {
        // Template arguments may contain quoted spaces and escaped quotes.
        std::string result;
        result.reserve(spelling.size());
        std::size_t argument_start = 0;
        char quote = 0;
        bool raw = false;
        unsigned float_depth = 0;
        for (std::size_t i = 0; i < spelling.size(); ++i) {
            const auto ch = spelling[i];
            if (quote) {
                result += ch;
                if (ch == quote) quote = 0;
                else if (!raw && ch == '\\' && i + 1 < spelling.size()) result += spelling[++i];
                continue;
            }
            if (ch == '"' || ch == '\'') {
                quote = ch;
                raw = ch == '"' && i && spelling[i - 1] == 'r';
            }
            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
                // A private template key preserves user-defined bitfloat<T>
                // while letting the usual splitter handle nested signatures.
                constexpr std::string_view keyword = "bitfloat";
                if (ch == '(' && !float_depth && result.ends_with(keyword)) {
                    const auto first = result.size() - keyword.size();
                    if (!first || std::string_view("<, (:>").contains(result[first - 1])) {
                        float_depth = 1;
                        result += "$<";
                        argument_start = result.size();
                        continue;
                    }
                }
                if (float_depth && ch == '(') ++float_depth;
                if (float_depth && ch == ')' && --float_depth == 0) {
                    result += '>';
                    continue;
                }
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

    std::optional<float_format> declaration_index::floating_format(type_symbol type) const {
        if (type == type_symbol::single) return float_format{32, 8};
        if (type == type_symbol::real) return float_format{64, 11};
        if (!is_struct_type(type)) return {};
        return native_definition(type).binary_format;
    }

    std::string qualify(std::string_view space, std::string_view name) {
        if (space.empty()) return std::string(name);
        std::string result;
        result.reserve(space.size() + 1 + name.size());
        result.append(space).push_back('.');
        result.append(name);
        return result;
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
        publish(file_declarations(index, source, tree), source, tree, pending);
    }

    file_declarations::file_declarations(std::size_t index, std::string_view source, const syntax_tree& tree) {
        scope.file_index = index;
        const auto spelling = [&](source_span span) { return path_name(span.text(source)); };
        for (const auto& type : tree.function_types) {
            auto& ref = function_types.emplace_back(index, spelling(type.span), type.abi,
                std::vector<std::string>{}, spelling(type.result), type.receiver);
            ref.parameters.reserve(type.parameters.size());
            for (auto parameter : type.parameters) ref.parameters.push_back(spelling(parameter));
        }
        for (const auto node : std::get<compilation_unit>(tree[tree.root].value).members) {
            const auto& value = tree[node].value;
            if (const auto* fn = std::get_if<function_declaration>(&value)) {
                if (fn->overloaded_operator != token_kind::bad_token) {
                    operators.push_back(fn->overloaded_operator);
                    continue;
                }
                // A local can infer a callback type from a bare function name.
                if (!fn->patterns.empty() || fn->has_receiver() || !fn->machine_target.empty() || fn->template_origin) continue;
                const auto abi = fn->external() ? fn->external()->abi : external_abi::c;
                auto& ref = functions.emplace_back(index, std::string{}, abi,
                    std::vector<std::string>{}, fn->return_type ? spelling(*fn->return_type) : "void");
                ref.parameters.reserve(fn->parameters.size());
                for (const auto& parameter : fn->parameters) ref.parameters.push_back(spelling(parameter.type));
                continue;
            }
            if (const auto* directive = std::get_if<namespace_directive>(&value)) {
                if (directive->is_import) scope.imports.push_back(path_name(directive->name.text(source)));
                else type_directives.push_back(node);
                continue;
            }
            if (std::holds_alternative<scalar_declaration>(value) || std::holds_alternative<native_type_declaration>(value) ||
                std::holds_alternative<enum_declaration>(value)) type_directives.push_back(node);
        }
    }

    // Preserve first declarations, forward completions and exception ordinals
    // by assigning IDs only on the caller in source order.
    void declaration_index::publish(file_declarations&& file, std::string_view source, const syntax_tree& tree, pending_types& pending, bool cpp_binding) {
        const auto index = file.scope.file_index;
        if (pending.scopes.size() <= index) pending.scopes.resize(index + 1);
        auto& scope = pending.scopes[index];
        scope.file_index = index;
        std::ranges::move(file.scope.imports, std::back_inserter(scope.imports));
        overloaded_operators.insert(file.operators.begin(), file.operators.end());
        std::ranges::move(file.function_types, std::back_inserter(pending.function_types));
        std::ranges::move(file.functions, std::back_inserter(pending.functions));
        auto& space = scope.name;
        for (const auto node : file.type_directives) {
            const auto& value = tree[node].value;
            if (const auto* directive = std::get_if<namespace_directive>(&value)) {
                space = path_name(directive->name.text(source));
                if (!space.empty()) namespaces.insert(space);
                if (directive->primitive && !space.empty()) primitive_namespaces.insert(space);
                continue;
            }
            if (const auto* decl = std::get_if<scalar_declaration>(&value); decl && decl->name.length) {
                if (!decl->patterns.empty()) continue;
                auto name = qualify(space, decl->name.text(source));
                const auto target = path_name(decl->base.text(source));
                const auto base = lookup_type(target);
                if (!types.emplace(name, decl->kind == scalar_kind::distinct ? distinct_type(scalars.size()) : base).second) continue;
                if (base == type_symbol::error && decl->kind == scalar_kind::alias)
                    pending.aliases.emplace(scalars.size(), pending_types::reference{ index, target });
                scalar_names.emplace(name, scalars.size());
                scalar_short_names.emplace(short_name(name));
                scalars.push_back({ std::move(name), base, decl->kind, decl->lower, decl->upper, index, node.index });
                continue;
            }
            if (const auto* record = std::get_if<native_type_declaration>(&value); record && record->name.length) {
                if (!record->patterns.empty()) continue;
                auto name = qualify(space, record->local_name(source));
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
                entry.cpp_object = cpp_binding && record->is_class && record->fields;
                entry.is_interface = record->is_interface;
                entry.abstract = record->abstract;
                entry.final_ = record->final_;
                entry.polymorphic = record->polymorphic;
                entry.is_union = record->is_union;
                entry.implicit_copy = record->implicit_copy;
                entry.copy = record->copy;
                entry.move = record->move;
                entry.explicit_copy = record->explicit_copy;
                entry.has_destructor = record->has_destructor;
                entry.field_initializers = record->field_initializers;
                entry.alignment = record->alignment;
                entry.packing = record->packing;
                if (record->enum_owner.length) {
                    entry.enum_owner = qualify(space, record->enum_owner.text(source));
                    entry.variant_index = record->variant_index;
                    entry.enum_parameters = record->enum_parameters;
                }
                const auto field_count = entry.fields.size() + (record->fields ? record->fields->size() : 0) + record->variants.size();
                entry.fields.reserve(field_count);
                entry.access.reserve(field_count);
                entry.visibility.reserve(field_count);
                if (record->fields) {
                    for (const auto& field : *record->fields) {
                        auto target = path_name(field.type.text(source));
                        const auto item = lookup_type(target);
                        if (!record->is_class && field.type.length && item == type_symbol::error)
                            pending.fields.emplace(std::pair{ slot, entry.fields.size() }, pending_types::reference{ index, std::move(target) });
                        entry.fields.emplace_back(field.name.length ? field.name.text(source) : "it", item);
                        entry.access.push_back(field.access);
                        entry.visibility.push_back(field.visibility);
                    }
                }
                for (const auto& variant : record->variants) {
                    const auto local = std::string(variant.name.text(source));
                    const auto found = types.find(qualify(entry.name, local));
                    entry.variants.emplace_back(local, variant.arity);
                    entry.fields.emplace_back("$" + local, found == types.end() ? type_symbol::error : found->second);
                    entry.access.push_back(field_access::val);
                    entry.visibility.push_back(member_visibility::private_);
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

    type_symbol declaration_index::variant_owner(const namespace_scope& scope, std::string_view path) const {
        const auto dot = path.rfind('.');
        if (dot == path.npos) return type_symbol::error;
        bool ambiguous = false;
        const auto type = resolve(scope, path.substr(0, dot), ambiguous);
        return is_data_enum(type) ? type : type_symbol::error;
    }

    declaration_index::declaration_index() {
        auto& object = native_types.emplace_back(native_type{ "object", 0, 0, {} });
        object.object = true;
        object.final_ = true;
    }

    void declaration_index::resolve_types(pending_types& pending) {
        types.try_emplace(native_definition(object_type).name, object_type);
        resolve_signatures_and_aliases(pending);
        // Aliases are fixed for this pass. Repeated fields in a single file
        // resolve against the same imports, even across different records.
        struct field_type {
            type_symbol type = type_symbol::error;
            bool read_only = false;
        };
        std::unordered_map<std::string_view, field_type> fields;
        std::size_t file = pending.scopes.size();
        for (const auto& [position, ref] : pending.fields) {
            if (file != ref.file_index) {
                fields.clear();
                file = ref.file_index;
            }
            const auto [it, fresh] = fields.try_emplace(ref.target);
            auto& field = it->second;
            if (fresh) {
                const auto& scope = pending.scopes[file];
                if (scalar(scope, ref.target)) continue;
                bool ambiguous = false;
                const auto type = resolve(scope, ref.target, ambiguous);
                if (native_field_type(type)) field = { type, read_only_alias(scope, ref.target) };
            }
            if (field.type == type_symbol::error) continue;
            auto& record = native_types[position.first];
            record.fields[position.second].second = field.type;
            if (field.read_only) record.access[position.second] = field_access::val;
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
            if (is_struct_type(native_types[i].base)) {
                users[include(native_types[i].base)].push_back(i);
                ++dependencies[i];
            }
            for (std::size_t j = 0; j < native_types[i].fields.size(); ++j) {
                const auto field = native_types[i].storage_type(j);
                const auto element = inline_element(field);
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
                const auto type = record.storage_type(&member - record.fields.data());
                const auto element = inline_element(type);
                return native_field_type(type) && (!is_struct_type(element) || native_definition(element).layout.size);
            });
            if (complete && (!record.fields.empty() || record.hierarchy() || record.erased() || !record.enum_owner.empty()) && !record.layout.size) {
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
                const auto element = inline_element(field);
                if (is_struct_type(element) && dependencies[static_cast<std::size_t>(element) - first_struct_type])
                    field = type_symbol::error;
            }
        }
    }

    type_symbol storage_type(std::string_view name, const std::function<type_symbol(std::string_view)>& resolve_base) {
        // The declaration or template argument owns the outer slot's access.
        // Reading the slot still produces a copyable pointer value.
        if (read_only_pointer(name)) name.remove_suffix(4);
        if (name.ends_with('?')) return optional_of(storage_type(name.substr(0, name.size() - 1), resolve_base));
        if (name.ends_with(']')) {
            const auto bracket = name.rfind('[');
            if (bracket == name.npos) return type_symbol::error;
            if (read_only_pointer(name.substr(0, bracket))) return type_symbol::error;
            const auto element = storage_type(name.substr(0, bracket), resolve_base);
            if (name.ends_with("[]")) {
                if (!native_field_type(element) || is_fixed_array(element) || array_rank(element) == 255) return type_symbol::error;
                return array_of(element);
            }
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
            const auto star = name.find('*', name.find_last_of(">]?") + 1);
            if (star == name.npos) return type_symbol::error;
            if (type == type_symbol::error) {
                const auto base = name.substr(0, star);
                type = base.ends_with(']') || base.ends_with('?') ? storage_type(base, resolve_base) : resolve_base(base);
            } else if (star != 0) return type_symbol::error;
            type = pointer_to(type, cv);
            if (type == type_symbol::error) return type;
            name.remove_prefix(star + 1);
        }
        return type;
    }

    std::optional<std::size_t> declaration_index::scalar(const namespace_scope& scope, std::string_view name) const {
        const auto id = named_type(scope, name);
        // Only range constraints travel separately from the value type.
        if (id && scalars[*id].kind == scalar_kind::alias) return scalars[*id].alias_of;
        return id && scalars[*id].distinct() ? std::nullopt : id;
    }

    std::optional<std::size_t> declaration_index::named_type(const namespace_scope& scope, std::string_view name) const {
        if (scalars.empty()) return {};
        // Reject absent names before qualifying them against every import.
        // C++ paths may be rewritten to a single generated identifier.
        if (!name.starts_with("cpp.") && !scalar_short_names.contains(short_name(name))) return {};
        bool ambiguous = false;
        const auto found = scope.lookup_type_path(types, name, ambiguous);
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
            if (found != written_signatures.end()) return found->second;
            if (name.ends_with('?')) return optional_of(resolve(scope, name.substr(0, name.size() - 1), ambiguous));
            if (name.starts_with('(') && name.ends_with(')') && function_type_spelling(name.substr(1)))
                return resolve(scope, name.substr(1, name.size() - 2), ambiguous);
            return type_symbol::error;
        }
        if (name.ends_with('?') && scalar(scope, name.substr(0, name.size() - 1))) return type_symbol::error;
        if (name.ends_with('?')) {
            const auto item = resolve(scope, name.substr(0, name.size() - 1), ambiguous);
            return incomplete(item) ? type_symbol::error : optional_of(item);
        }
        // When an alias denotes a read-only pointer slot, another '*' must
        // preserve that permission on the inner slot.
        if (const auto star = name.find('*'); star != name.npos && read_only_alias(scope, name.substr(0, star)))
            return resolve(scope, "view " + std::string(name), ambiguous);
        return storage_type(name, [&](std::string_view base) {
            const auto builtin = lookup_type(base);
            if (builtin != type_symbol::error) return builtin;
            if (base != name && scalar(scope, base)) return type_symbol::error;
            if (name.ends_with(']') && !name.contains('*') && read_only_alias(scope, base)) return type_symbol::error;
            const auto found = scope.lookup_type_path(types, base, ambiguous);
            // Importing an enum together with a compatibility alias for
            // that same declaration still identifies one enum. Do not merge
            // scalar aliases, which may impose different ranges or access.
            if (ambiguous && !base.contains('.')) {
                auto shared = type_symbol::error;
                for (const auto& space : scope.imports) {
                    const auto candidate = types.find(qualify(space, base));
                    if (candidate == types.end()) continue;
                    if (!is_enum_type(candidate->second) || (shared != type_symbol::error && candidate->second != shared))
                        return type_symbol::error;
                    shared = candidate->second;
                }
                if (shared != type_symbol::error) {
                    ambiguous = false;
                    return shared;
                }
            }
            // The built-in object record lives in the unnamed namespace.
            // Preserve an explicit local or imported type of the same name.
            if (found == types.end() && !ambiguous && base == "object") return object_type;
            return found == types.end() ? type_symbol::error : found->second;
        });
    }

    const enumeration& declaration_index::definition(type_symbol type) const {
        return enums.at(static_cast<std::size_t>(type) - first_enum_type);
    }

    bool declaration_index::has_enumerator(type_symbol type, std::string_view member) const {
        if (is_enum_type(type)) return std::ranges::contains(definition(type).members, member);
        return is_data_enum(type) && std::ranges::contains(native_definition(type).variants, member, &enum_variant::name);
    }

    std::size_t declaration_index::enumerator_count(type_symbol type) const {
        if (is_enum_type(type)) return definition(type).members.size();
        return is_variant(type) ? 1 : native_definition(type).variants.size();
    }

    std::string_view declaration_index::enumerator_name(type_symbol type, std::size_t ordinal) const {
        if (is_enum_type(type)) {
            const auto& names = definition(type).members;
            return ordinal < names.size() ? std::string_view(names[ordinal]) : std::string_view{};
        }
        const auto& record = native_definition(type);
        if (is_variant(type)) return short_name(std::string_view(record.name).substr(0, record.name.find('<')));
        return ordinal < record.variants.size() ? std::string_view(record.variants[ordinal].name) : std::string_view{};
    }

    const native_type& declaration_index::native_definition(type_symbol type) const {
        const auto base = is_class_type(type) ? first_class_type : first_struct_type;
        return native_types.at(static_cast<std::size_t>(type) - base);
    }

    bool declaration_index::derives(type_symbol type, type_symbol base) const {
        if (!is_native_type(base)) return false;
        for (auto current = type; is_native_type(current); current = native_definition(current).base) {
            if (current == base) return true;
        }
        return false;
    }

    bool declaration_index::subtype(type_symbol type, type_symbol target) const {
        if (type == target) return true;
        if (!is_native_type(target) || type == type_symbol::error || type == type_symbol::void_type) return false;
        const auto& expected = native_definition(target);
        if (expected.object) return type != type_symbol::null_pointer && !contains_string_view(type);
        if (!expected.is_interface) return derives(type, target);
        return implemented_interface(type, target) != type_symbol::error;
    }

    type_symbol declaration_index::implemented_interface(type_symbol type, type_symbol target) const {
        const auto& expected = native_definition(target);
        auto compatible = type_symbol::error;
        std::vector<type_symbol> pending{ type };
        std::set<type_symbol> seen;
        while (!pending.empty()) {
            const auto candidate = pending.back();
            pending.pop_back();
            if (candidate == target) return target;
            if (!is_native_type(candidate) || !seen.insert(candidate).second) continue;
            const auto& record = native_definition(candidate);
            if (compatible == type_symbol::error && record.is_interface && record.file_index == expected.file_index && record.node_index == expected.node_index &&
                !record.variances.empty() && record.type_arguments.size() == expected.type_arguments.size()) {
                bool valid = true;
                for (std::size_t i = 0; i < record.type_arguments.size(); ++i) {
                    const auto& actual = record.type_arguments[i];
                    const auto& required = expected.type_arguments[i];
                    if (actual == required) continue;
                    if (actual.read_only != required.read_only || actual.scalar != required.scalar ||
                        !std::holds_alternative<std::monostate>(actual.value) || !std::holds_alternative<std::monostate>(required.value)) {
                        valid = false;
                        break;
                    }
                    auto from = actual.type;
                    auto to = required.type;
                    if (record.variances[i] == variance::in) std::swap(from, to);
                    if (record.variances[i] == variance::invariant || (!is_class_type(from) && !erased(from)) ||
                        (!is_class_type(to) && !erased(to)) || !subtype(from, to)) { valid = false; break; }
                }
                // Prefer an exact implementation even when a variant one was seen first.
                if (valid) compatible = candidate;
            }
            if (record.base != type_symbol::error) pending.push_back(record.base);
            pending.insert(pending.end(), record.implemented_interfaces.begin(), record.implemented_interfaces.end());
        }
        return compatible;
    }

    type_symbol declaration_index::field_owner(type_symbol type, std::string_view member) const {
        for (; is_native_type(type); type = native_definition(type).base) {
            const auto& record = native_definition(type);
            if (std::ranges::any_of(record.fields, [&](const auto& field) { return field.first == member; }) ||
                record.properties.contains(member) || std::ranges::contains(record.mapped_fields, member, &mapped_field::name)) return type;
        }
        return type_symbol::error;
    }

    bool declaration_index::borrows_region(type_symbol owner, type_symbol field) const {
        if (!is_class_type(owner) || span_pointer(field) == type_symbol::error) return false;
        return std::ranges::any_of(native_definition(owner).fields, [&](const auto& member) {
            return is_class_type(member.second) && native_definition(member.second).opaque_class;
        });
    }

    bool declaration_index::has_mutable_fields(type_symbol type) const {
        type = inline_element(type);
        if (!is_struct_type(type)) return false;
        const auto& record = native_definition(type);
        if (std::ranges::contains(record.access, field_access::mut_var)) return true;
        if (record.recursive || record.invalid_layout) return false;
        for (std::size_t i = 0; i < record.fields.size(); ++i)
            if (has_mutable_fields(record.storage_type(i))) return true;
        return false;
    }

    bool declaration_index::contains_pointer(type_symbol type) const {
        while (has_array_storage(type)) type = element_type(type);
        if (is_fixed_array(type)) return contains_pointer(fixed_element(type));
        if (!is_struct_type(type)) return is_pointer(type);
        const auto& record = native_definition(type);
        if (record.invalid_layout || record.recursive) return false;
        for (std::size_t i = 0; i < record.fields.size(); ++i)
            if (!record.reference(i) && contains_pointer(record.fields[i].second)) return true;
        return false;
    }

    namespace {
        template<class Test>
        bool any_field(const declaration_index& declarations, type_symbol type, Test test) {
            if (is_fixed_array(type)) return test(fixed_element(type));
            if (inline_optional(type)) return test(element_type(type));
            if (!is_struct_type(type)) return false;
            const auto& record = declarations.native_definition(type);
            if (record.invalid_layout || record.recursive || record.incomplete) return false;
            if (is_struct_type(record.base) && test(record.base)) return true;
            for (std::size_t i = 0; i < record.fields.size(); ++i)
                if (!record.reference(i) && test(record.fields[i].second)) return true;
            return false;
        }
    }

    bool declaration_index::contains_reference(type_symbol type) const {
        if (is_struct_type(type) && std::ranges::any_of(native_definition(type).access, reference_field)) return true;
        return any_field(*this, type, [&](auto field) { return contains_reference(field); });
    }

    bool declaration_index::needs_drop(type_symbol type) const {
        if (owns_handle(type) || erased(type)) return true;
        if (is_struct_type(type) && native_definition(type).has_destructor) return true;
        return any_field(*this, type, [&](auto field) { return needs_drop(field); });
    }

    bool declaration_index::trivial_operation(type_symbol type, lifetime_operation operation) const {
        if (type == type_symbol::void_type || type == type_symbol::error) return false;
        if (operation == lifetime_operation::destroy) return !needs_drop(type);
        // A direct copy may select an explicit constructor. Copies of subobjects cannot.
        const bool copy = operation == lifetime_operation::copy;
        if (copy ? !can_copy(type, true) : !can_move(type)) return false;
        auto nontrivial = [&](auto&& self, type_symbol value) -> bool {
            if (owns_handle(value) || erased(value)) return true;
            if (is_struct_type(value)) {
                const auto& record = native_definition(value);
                if (record.incomplete || record.invalid_layout || record.recursive || record.polymorphic) return true;
                if ((copy ? record.copy : record.move) == special_member::custom) return true;
            }
            return any_field(*this, value, [&](auto field) { return self(self, field); });
        };
        return !nontrivial(nontrivial, type);
    }

    declaration_index::field_order declaration_index::initialization_order(type_symbol type) const {
        const auto& record = native_definition(type);
        field_order order;
        if (record.is_union || !record.variants.empty() || record.erased()) return order;
        // An observable copy or move can impose an order even if the
        // field has no destructor. Class handles never copy their fields.
        auto custom_transfer = [&](auto self, type_symbol field) -> bool {
            if (is_struct_type(field)) {
                const auto& nested = native_definition(field);
                if (nested.copy == special_member::custom || nested.move == special_member::custom) return true;
            }
            return any_field(*this, field, [&](type_symbol item) { return self(self, item); });
        };
        std::vector<bool> tracked(record.fields.size());
        for (std::size_t i = 0; i < record.fields.size(); ++i) {
            const auto field = record.storage_type(i);
            if (!needs_drop(field) && (!is_struct_type(type) || !custom_transfer(custom_transfer, field))) continue;
            order.fields.push_back(i);
            tracked[i] = true;
        }
        if (order.fields.size() < 2 || record.field_initializers.empty()) return order;
        // On a fixed-order path every initialized set is a prefix of
        // the same sequence. At a join retain the shortest guaranteed
        // prefix. Reassigning a completed field does not change its order.
        std::vector<std::size_t> fixed;
        std::vector<std::size_t> position(record.fields.size(), record.fields.size());
        struct choice { std::size_t start, shortest; };
        std::vector<choice> branches;
        for (const auto& assignments : record.field_initializers) {
            std::size_t ready = 0;
            for (auto [operation, index] : assignments) {
                using enum initialization_step::kind;
                if (operation == branch) branches.push_back({ ready, order.fields.size() });
                else if (operation == alternative) {
                    auto& path = branches.back();
                    path.shortest = std::min(path.shortest, ready);
                    ready = path.start;
                } else if (operation == join) {
                    ready = std::min(ready, branches.back().shortest);
                    branches.pop_back();
                } else if (index < tracked.size() && tracked[index] && position[index] >= ready) {
                    if (ready == fixed.size()) {
                        position[index] = ready;
                        fixed.push_back(index);
                    }
                    if (position[index] != ready) {
                        order.index_bytes = record.fields.size() <= 256 ? 1 : record.fields.size() <= 65536 ? 2 : 4;
                        return order;
                    }
                    ++ready;
                }
            }
        }
        if (fixed.size() == order.fields.size()) order.fields = std::move(fixed);
        return order;
    }

    bool declaration_index::can_copy(type_symbol type, bool explicit_use) const {
        if (is_struct_type(type)) {
            const auto& record = native_definition(type);
            if (record.copy == special_member::deleted || (record.explicit_copy && !explicit_use)) return false;
            if (record.copy == special_member::custom) return true;
            if (record.copy == special_member::implicit && (record.has_destructor || record.move == special_member::custom)) return false;
        }
        return !any_field(*this, type, [&](auto field) { return !can_copy(field); });
    }

    bool declaration_index::can_move(type_symbol type) const {
        if (is_struct_type(type)) {
            const auto operation = native_definition(type).move;
            if (operation == special_member::deleted) return false;
            if (operation == special_member::custom) return true;
        }
        return !any_field(*this, type, [&](auto field) { return !can_move(field); });
    }

    bool declaration_index::custom_move(type_symbol type) const {
        if (is_struct_type(type) && native_definition(type).move == special_member::custom) return true;
        return any_field(*this, type, [&](auto field) { return custom_move(field); });
    }

    bool declaration_index::indirect_result(type_symbol type) const {
        if (is_struct_type(type)) {
            const auto& record = native_definition(type);
            if (record.hierarchy() || record.erased() || record.has_destructor || record.copy != special_member::implicit || record.move != special_member::implicit) return true;
        }
        return any_field(*this, type, [&](auto field) { return owns_handle(field) || indirect_result(field); });
    }

    std::size_t declaration_index::storage_offset(std::span<const storage_step> path) const {
        std::size_t offset = 0;
        for (const auto& step : path) {
            if (is_fixed_array(step.owner)) offset += step.index * layout_of(fixed_element(step.owner)).size;
            else offset += layout_of(step.owner).offsets.at(step.index);
        }
        return offset;
    }

    storage_layout declaration_index::layout_of(type_symbol type) const {
        if (is_descriptor(type)) return { sizeof(void*), alignof(void*) };
        if (type == type_symbol::exception_type) return { 2 * sizeof(void*), alignof(void*) };
        type = representation(type);
        // Keep byte offsets and the corresponding backend bit counts in range.
        constexpr auto max_size = std::numeric_limits<std::size_t>::max() / 8;
        if (is_fixed_array(type)) {
            const auto element = layout_of(fixed_element(type));
            if (!element.size || fixed_length(type) > max_size / element.size) return {};
            return { element.size * fixed_length(type), element.alignment, {}, element.explicit_padding };
        }
        if (is_optional(type)) {
            if (owns_handle(type)) return { sizeof(void*), alignof(void*) };
            const auto payload = layout_of(element_type(type));
            if (!payload.size || payload.size > max_size - payload.alignment) return {};
            return { payload.alignment + payload.size, payload.alignment, { 0, payload.alignment }, payload.explicit_padding };
        }
        if (!is_struct_type(type)) {
            if (type == type_symbol::boolean) return { 1, 1 };
            if (is_enum_type(type)) return { 4, 4 };
            if (is_pointer(type) || is_function_pointer(type) || owns_handle(type)) return { sizeof(void*), alignof(void*) };
            if (type == type_symbol::single) return { sizeof(float), alignof(float) };
            if (type == type_symbol::real) return { sizeof(double), alignof(double) };
            if (!has_layout(type)) return {};
            return { stride(type), integer_alignment(type) };
        }
        const auto& record = native_definition(type);
        if (record.incomplete || record.recursive || record.invalid_layout) return {};
        if (record.layout.size) return record.layout;
        if (record.erased()) return { 2 * sizeof(void*), alignof(void*), { 0, sizeof(void*) } };
        auto align = [](std::size_t offset, std::size_t alignment) {
            return (offset + alignment - 1) & ~(alignment - 1);
        };
        storage_layout result;
        if (!record.enum_owner.empty() && record.fields.empty()) return { 1, 1 };
        if (!record.variants.empty()) {
            result.alignment = alignof(std::int32_t);
            std::size_t largest = 0;
            for (const auto& [name, member] : record.fields) {
                const auto payload = layout_of(member);
                if (!payload.size) return {};
                largest = std::max(largest, payload.size);
                result.alignment = std::max(result.alignment, payload.alignment);
            }
            const auto offset = align(sizeof(std::int32_t), result.alignment);
            if (largest > max_size - offset) return {};
            result.size = align(offset + largest, result.alignment);
            if (result.size > max_size) return {};
            result.offsets.assign(record.fields.size(), offset);
            result.explicit_padding = true;
            return result;
        }
        if (is_struct_type(record.base)) {
            const auto prefix = layout_of(record.base);
            result.size = prefix.size;
            result.alignment = prefix.alignment;
        } else if (record.polymorphic) {
            result.size = sizeof(void*);
            result.alignment = alignof(void*);
        }
        result.explicit_padding = record.is_union || record.packing || record.alignment;
        for (std::size_t i = 0; i < record.fields.size(); ++i) {
            const auto item = layout_of(record.storage_type(i));
            if (!item.size) return {};
            const auto alignment = record.packing ? std::min(item.alignment, record.packing) : item.alignment;
            result.alignment = std::max(result.alignment, alignment);
            result.explicit_padding |= item.explicit_padding;
            const auto offset = record.is_union ? 0 : align(result.size, alignment);
            if (offset > max_size - item.size) return {};
            result.offsets.push_back(offset);
            result.size = std::max(result.size, offset + item.size);
        }
        if (!record.field_initializers.empty()) {
            const auto bytes = initialization_order(type).bytes();
            if (bytes > max_size - result.size) return {};
            result.explicit_padding |= bytes != 0;
            result.size += bytes;
        }
        if (record.alignment && record.alignment < result.alignment) return {};
        result.alignment = std::max(result.alignment, record.alignment);
        result.size = align(result.size, result.alignment);
        if (result.size > max_size) return {};
        return result;
    }

    std::string declaration_index::spelling(type_symbol type) const {
        if (is_distinct_type(type)) return distinct_definition(type).name;
        if (is_function_pointer(type)) {
            const auto& fn = signature(type);
            std::string text = fn.abi == external_abi::system ? "extern \"system\" (" : "(";
            if (fn.receiver) text = spelling(fn.parameters.front()) + ".(";
            for (const auto parameter : std::span(fn.parameters).subspan(fn.receiver)) {
                if (text.back() != '(') text += ", ";
                text += spelling(parameter);
            }
            return text + ") -> " + spelling(fn.result);
        }
        if (is_native_type(type)) {
            if (const auto format = floating_format(type))
                return "bitfloat(" + std::to_string(format->width) + ", " + std::to_string(format->exponent) + ")";
            return native_definition(type).name;
        }
        if (is_descriptor(type)) {
            static constexpr std::string_view names[] = { "type", "field", "method", "constructor", "parameter", "function", "lifetime" };
            return std::string(names[static_cast<std::size_t>(type) - static_cast<std::size_t>(type_symbol::reflected_type)]) + " descriptor";
        }
        if (type == type_symbol::reflection) return "compile-time descriptor";
        if (type == type_symbol::null_pointer) return "null";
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
        if (is_optional(type)) {
            const auto element = element_type(type);
            return is_function_pointer(element) ? "(" + spelling(element) + ")?" : spelling(element) + "?";
        }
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
