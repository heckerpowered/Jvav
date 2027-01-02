#include <analysis.h>

#include <algorithm>
#include <string>

namespace jvav {
    namespace {
        constexpr instruction_reference builtin(std::string_view label, std::string_view signature, std::string_view documentation) {
            return { label, signature, documentation, "", true };
        }

        constexpr std::string_view assumption_documentation =
            "Establishes a side-effect-free condition without a runtime check. Unproven conditions require unsafe. "
            "Combine __readable, __writable and __aligned with &&.";

        constexpr std::string_view exclusive_documentation =
            "Compile-time exclusive access to a named resource. Use in requires, unsafe requires, ensures or a standalone __assume.";

        constexpr instruction_reference builtins[] = {
            builtin("dibs", "dibs(resource): bool", exclusive_documentation),
            builtin("proveit", "proveit(expression, message: string = ...)",
                    "Requires proof on every admitted path. Success is silent. Failure reports the optional string literal with a counterexample or the analysis limit."),
            builtin("sayswho", "sayswho(expression)",
                    "Explains a Boolean fact without executing it. Use sayswho(noexcept(f(x))) for exception dependencies or sayswho(monotonic(f(x))) for ordering."),
            builtin("is_literal", "is_literal(expression): bool",
                    "True at compile time for a literal or a template parameter forwarding one. A variable initialized with a literal yields false."),
            builtin("trustme", "fun trustme(condition: bool): void", assumption_documentation),
            builtin("__addressof", "fun __addressof(obj: C): view void*",
                    "Returns a stable, non-owning address identifying the class object. The address grants no access to its bytes. Use &obj for the address of the variable holding the reference."),
            builtin("__aligned", "__aligned(ptr: T*, bytes: usize): bool",
                    "Inside __assume, promises a power-of-two byte alignment. The alignment must be constant."),
            builtin("__assume", "fun __assume(condition: bool): void", assumption_documentation),
            builtin("__assume_bounds", "fun __assume_bounds(ptr: T*, count: usize): T*",
                    "Compatibility form returning the same pointer. Prefer __assume with __readable or __writable. "
                    "Unproven bounds require unsafe."),
            builtin("__exchange_acquire", "fun __exchange_acquire(ptr: uint32*, value: uint32): uint32",
                    "Atomically replaces the word at ptr with value and returns the previous value. "
                    "Uses acquire ordering. Requires a live, readable and writable word aligned to 4 bytes. Use unsafe only for unproven requirements."),
            builtin("__exclusive", "__exclusive(resource): bool", exclusive_documentation),
            builtin("__fastfail", "noreturn fun __fastfail(): void",
                    "Terminates execution immediately with a trap. Control never returns to the caller."),
            builtin("__fault_transfer", "unsafe fun __fault_transfer(dst: byte*, src: view byte*, count: usize): uintptr",
                    "Copies disjoint live byte ranges. Returns zero on success or an opaque fault status. Prefer __fault_copy in std.memory.mapping."),
            builtin("__fence", "__fence(order: enum): void",
                    "Emits a thread fence. The five enum members select relaxed (no fence), acquire, release, acquire-release and sequentially consistent ordering, in declaration order."),
            builtin("__readable", "__readable(ptr: T*, count: usize): bool",
                    "Inside __assume, promises count readable elements starting at a named pointer."),
            builtin("__store_release", "fun __store_release(ptr: uint32*, value: uint32): void",
                    "Atomically stores value at ptr with release ordering. "
                    "Requires a live, writable word aligned to 4 bytes. Use unsafe only for unproven requirements."),
            builtin("__syscall3", "unsafe fun __syscall3(number: usize, a: usize, b: usize, c: usize): isize",
                    "Issues a native three-argument system call. Use the target kernel ABI. Errors return negative errno."),
            builtin("__syscall6", "unsafe fun __syscall6(number: usize, a: usize, b: usize, c: usize, d: usize, e: usize, f: usize): isize",
                    "Issues a native six-argument system call. Errors return negative errno."),
            builtin("__system_error", "fun __system_error(reason: enum, code: uintptr): exception",
                    "Preserves the exception member for matching. Capture the positive OS error code at the failing operation. Zero means no system cause."),
            builtin("__writable", "__writable(ptr: T*, count: usize): bool",
                    "Inside __assume, promises count writable elements starting at a named mutable pointer.")
        };

        using namespace std::string_view_literals;
        constexpr instruction_reference catalog[] = {
#include "instructions.inc"
        };
    } // namespace

    const instruction_reference* find_instruction(std::string_view name) {
        for (const auto& entry : builtins) if (name == entry.label) return &entry;
        const auto entry = std::ranges::lower_bound(catalog, name, {}, &instruction_reference::label);
        return entry != std::end(catalog) && entry->label == name ? entry : nullptr;
    }

    std::string_view analysis::instruction_catalog::description(const instruction_reference& entry) const {
        if (entry.callable) return localized(entry.documentation);
        if (chinese && !entry.chinese_documentation.empty()) return entry.chinese_documentation;
        return entry.documentation;
    }

    std::string analysis::instruction_catalog::reference_markdown(const instruction_reference& entry, bool include_encoding) const {
        const auto usage = chinese && !entry.chinese_usage.empty() ? entry.chinese_usage : entry.usage;
        std::string result(usage);
        if (usage.empty() || include_encoding) {
            if (!usage.empty()) result += chinese ? "\n\n**编码参考**\n\n" : "\n\n**Encoding reference**\n\n";
            result += "```text\n";
            result += description(entry);
            result += "\n```";
        }
        return result;
    }

    json::value analysis::instruction_completions(std::size_t index, std::size_t byte, std::string_view prefix, bool statement, json::array items) const {
        const std::string_view text = *files[index].text;
        const auto start = byte - prefix.size();
        const auto end = std::min(text.size(), text.find_first_not_of(identifier_characters, byte));
        const auto replace = range(index, { start, end - start });
        return instructions.references(prefix, statement ? &context.files[index].scope : nullptr, import_point(index), replace, std::move(items));
    }

    json::value analysis::instruction_catalog::references(std::string_view prefix, const mamba::namespace_scope* statement, const import_insertion& insertion, const json::object& replace, json::array items) const {
        for (const auto& entry : builtins) {
            if (!entry.label.starts_with(prefix)) continue;
            items.push_back(json::object{
                { "label", entry.label }, { "kind", 3 }, { "detail", entry.name }, { "documentation", description(entry) }
            });
        }

        for (std::string_view target : { "__aarch64_", "__x86_64_", "__jvm_", "__msil_" }) {
            if (target != prefix && target.starts_with(prefix)) {
                items.push_back(json::object{ { "label", target }, { "kind", 9 }, { "detail", localized("Instruction reference") } });
            }
        }

        // Refresh after the first underscore, before the client can filter
        // an ordinary identifier list down to unrelated names containing "_".
        constexpr std::size_t limit = 128;
        if (prefix.size() > 2) {
            const auto query = prefix.substr(2);
            std::size_t count = 0;
            for (const auto& entry : catalog) {
                const auto marker = entry.name.find(' ');
                const auto target = entry.name.substr(0, marker);
                const auto mnemonic = entry.label.substr(target.size() + 3);
                auto search = query;
                if (query.starts_with(target) && query.size() > target.size() && query[target.size()] == '_') {
                    search.remove_prefix(target.size() + 1);
                }
                const bool alias = !search.empty() && entry.alias.starts_with(search);
                if (!entry.label.starts_with(prefix) && !mnemonic.starts_with(query) && !alias) continue;
                if (count++ == limit) break;
                auto filter = std::string(prefix);
                if (alias && !mnemonic.starts_with(search)) filter += entry.alias.substr(search.size());
                else if (mnemonic.starts_with(query)) filter += mnemonic.substr(query.size());
                else filter = entry.label;

                // Keep the catalog spelling searchable, but insert the
                // callable Jvav name when this statement can use it.
                if (const auto* op = statement ? callable_instruction(*statement, entry) : nullptr) {
                    auto item = assembly_completion(*statement, *op, insertion);
                    item["filterText"] = filter;
                    item["textEdit"] = json::object{ { "range", replace }, { "newText", op->name } };
                    items.push_back(std::move(item));
                    continue;
                }
                items.push_back(json::object{
                    { "label", entry.label }, { "kind", 1 }, { "filterText", filter },
                    { "detail", std::string(entry.name) + std::string(localized(" (reference only)")) },
                    { "documentation", json::object{ { "kind", "markdown" }, { "value", reference_markdown(entry, false) } } }
                });
            }
        }
        return json::object{ { "isIncomplete", true }, { "items", std::move(items) } };
    }
} // namespace jvav
