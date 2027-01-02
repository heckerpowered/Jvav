#include <library_roles.h>
#include <code_analysis/transitions.h>
#include <code_analysis/lexer/lexer.h>

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mamba {
    namespace {
        using namespace std::literals;
        using paths = std::vector<std::string>;
        using index = std::size_t;
        constexpr auto prefix = "__jvav_transition_"sv;

        bool overlaps(std::string_view a, std::string_view b) {
            if (a.size() > b.size()) std::swap(a, b);
            return b.starts_with(a) && (a.size() == b.size() || b[a.size()] == '.');
        }

        struct lexeme {
            std::string_view text;
            index start, end, mate;
            bool identifier;
        };

        struct unit {
            index file;
            std::string_view source, filename;
            std::vector<lexeme> tokens;
            std::map<index, std::pair<index, std::string>> edits;
            std::string declarations;

            [[noreturn]] void fail(index at, std::string_view reason) const {
                const auto offset = at < tokens.size() ? tokens[at].start : source.size();
                throw std::invalid_argument(std::string(filename) + ":" +
                    std::to_string(1 + std::ranges::count(source.substr(0, offset), '\n')) + ": transition: " + std::string(reason));
            }

            unit(index file, std::string_view source, std::string_view filename) : file(file), source(source), filename(filename) {
                std::vector<index> stack;
                std::visit([&](const auto& columns) {
                    for (index i = 0; i < columns.kinds.size(); ++i) {
                        const auto start = columns.starts[i];
                        const auto word = source.substr(start, columns.lengths[i]);
                        const auto id = tokens.size();
                        tokens.push_back({word, start, start + columns.lengths[i], id, columns.kinds[i] == token_kind::identifier});
                        if (word == "(" || word == "[" || word == "{") stack.push_back(id);
                        if (word == ")" || word == "]" || word == "}") {
                            if (stack.empty()) fail(id, "unmatched delimiter");
                            const auto open = stack.back();
                            stack.pop_back();
                            if (tokens[open].text != (word == ")" ? "(" : word == "]" ? "[" : "{")) fail(id, "mismatched delimiter");
                            tokens[id].mate = open;
                            tokens[open].mate = id;
                        }
                    }
                }, lex({0, source}));
                if (!stack.empty()) fail(stack.back(), "unclosed delimiter");
            }

            std::string_view operator[](index i) const { return i < tokens.size() ? tokens[i].text : ""sv; }
            bool name(index i) const { return i < tokens.size() && tokens[i].identifier; }
            index next(index i) const { return i < tokens.size() ? std::max(i, tokens[i].mate) + 1 : i + 1; }
            index arguments(index callee) const {
                auto i = callee+1;
                if ((*this)[i] == "<") while (i < tokens.size() && (*this)[i] != "(" && (*this)[i] != "}") ++i;
                return i;
            }
            bool newline(index i) const {
                return i && i < tokens.size() && source.substr(tokens[i-1].end, tokens[i].start - tokens[i-1].end).find_first_of("\r\n") != std::string_view::npos;
            }
            std::string slice(index a, index b) const {
                if (b <= a) return {};
                if (b > tokens.size()) fail(a, "incomplete expression");
                return std::string(source.substr(tokens[a].start, tokens[b-1].end - tokens[a].start));
            }
            std::string path(index& i) const {
                if (!name(i)) fail(i, "expected a named root or field");
                std::string result((*this)[i++]);
                while ((*this)[i] == "." && name(i+1) && (*this)[i+2] != "(" && (*this)[i+2] != "{") {
                    result += "." + std::string((*this)[i+1]);
                    i += 2;
                }
                return result;
            }
            void replace(index first, index end, std::string text) {
                if (first >= end || end > tokens.size()) fail(first, "invalid transition expression");
                edits[first] = {end, std::move(text)};
            }
            std::string render(index first, index end) const {
                if (first == end) return {};
                std::string out;
                auto pos = tokens[first].start;
                for (auto it = edits.lower_bound(first); it != edits.end() && it->first < end; ++it) {
                    const auto& [last, text] = it->second;
                    if (tokens[it->first].start < pos) continue;
                    out += source.substr(pos, tokens[it->first].start - pos);
                    out += text;
                    pos = tokens[last-1].end;
                }
                out += source.substr(pos, tokens[end-1].end - pos);
                return out;
            }
            std::string finish() const {
                return std::string(source.substr(0, tokens.front().start)) + render(0, tokens.size()) +
                    std::string(source.substr(tokens.back().end)) + declarations;
            }
        };

        struct clause { index field, first, end; };
        struct result_block { index open, end; std::vector<clause> fields; };
        struct producer {
            std::string name;
            paths reads, writes;
            std::set<index> conditional;
            std::string record;
            bool pure = false;
            // A forwarding return uses the callee's physical result and
            // projects its input dependencies onto the caller's parameter.
            std::string forwarding;
            index file = 0, argument = 0, parameter = 0;
            std::string root;
            bool scalar() const { return writes.size() == 1 && conditional.empty(); }
        };
        using producers = std::map<std::string, producer, std::less<>>;

        index slot(paths& fields, const std::string& path) {
            const auto it = std::ranges::find(fields, path);
            if (it != fields.end()) return it - fields.begin();
            fields.push_back(path);
            return fields.size() - 1;
        }

        bool assignment(std::string_view word) {
            return word == "=" || word == "+=" || word == "-=" || word == "*=" || word == "/=" ||
                   word == "%=" || word == "^=" || word == "&=" || word == "|=" || word == "<<=" || word == ">>=";
        }

        // A field clause is not an assignment expression. Preserve its source
        // order when different return paths enumerate fields in different orders.
        result_block parse_result_block(unit& u, index open, producer& p) {
            result_block result{open, u.next(open), {}};
            const auto close = result.end - 1;
            auto i = open + 1;
            while (i < close) {
                const auto start = i;
                const auto path = u.path(i);
                if (u[i] != "=") u.fail(i, "expected '=' after field path");
                const auto field = slot(p.writes, path);
                for (const auto& other : result.fields)
                    if (overlaps(p.writes[other.field], path)) u.fail(start, "overlapping replacements");
                const auto first = ++i;
                while (i < close && u[i] != "," && u[i] != ";") {
                    if (i > first && u.newline(i) && u.name(i)) {
                        auto probe = i;
                        u.path(probe);
                        if (u[probe] == "=") break;
                    }
                    i = u.next(i);
                }
                if (first == i) u.fail(i, "expected a replacement value");
                result.fields.push_back({field, first, i});
                if (u[i] == "," || u[i] == ";") ++i;
            }
            return result;
        }

        index declare(unit& u, index fn, producers& all) {
            index args = fn + 2;
            if (u[args] == "<") while (!u[args].empty() && u[args] != "(" && u[args] != "{") ++args;
            if (u[args] != "(") return fn + 1;
            const auto colon = u.next(args);
            if (u[colon] != ":" || u[colon+1] != "transition" || !u.name(colon+2)) return fn + 1;
            if (!u.name(fn+1) || !u.name(args+1) || u[args+2] != ":" || u[args+3] != "transition")
                u.fail(args, "the first parameter must designate the transition root");
            auto end_type = args + 4;
            int depth = 0;
            while (end_type < colon - 1 && (depth || u[end_type] != ",")) {
                if (u[end_type] == "=") u.fail(end_type, "a root cannot have a default argument");
                if (u[end_type] == "<") ++depth;
                if (u[end_type] == ">") --depth;
                if (u[end_type] == ">>") depth -= 2;
                ++end_type;
            }
            if (depth || end_type == args+4) u.fail(args, "invalid transition root type");
            for (auto j = end_type; j < colon; ++j)
                if (u[j] == ":" && u[j+1] == "transition") u.fail(j, "a transition has exactly one root");
            auto body = colon + 2;
            for (auto j = args+4; j < end_type; ++j, ++body)
                if (u[j] != u[body]) u.fail(body, "input and output root types differ");
            if (u[body] != "{") u.fail(body, "expected a transition body");
            const auto name = std::string(u[fn+1]);
            auto [it, added] = all.try_emplace(name);
            if (!added) u.fail(fn, "overloaded transition producers require distinct names");
            auto& p = it->second;
            p.name = name;
            bool inline_policy = false;
            for (auto j = fn; j; --j) {
                const auto modifier = u[j-1];
                if (modifier == "pure") p.pure = true;
                else if (modifier == "inline" || modifier == "forceinline" || modifier == "constant_time") inline_policy = true;
                else if (modifier != "noexcept" && modifier != "noalloc" && modifier != "nodiscard" && modifier != "constexpr") break;
            }
            // Expose sparse fields to the backend's ordinary scalar replacement.
            if (!inline_policy) u.replace(fn, fn+1, "inline fun");
            p.record = std::string(prefix) + "patch_" + name;
            const auto root = std::string(u[args+1]);
            std::vector<result_block> results;
            std::set<index> labels;
            for (auto i = body+1; i < u.next(body)-1; ++i) {
                if (u[i] == "return") {
                    if (u.name(i+1) && u[i+2] == "(" && u[i+3] == root &&
                        (u[i+4] == ")" || u[i+4] == ",") && p.forwarding.empty() && results.empty()) {
                        p.forwarding = u[i+1];
                        p.file = u.file;
                        p.argument = i+3;
                        p.parameter = args+3;
                        p.root = root;
                        i += 3;
                        continue;
                    }
                    if (u[i+1] != "{" || !p.forwarding.empty()) u.fail(i, "expected a transition result block");
                    results.push_back(parse_result_block(u, i+1, p));
                    for (auto field : results.back().fields) {
                        auto label = field.first - 2;
                        while (label >= 2 && u[label-1] == ".") label -= 2;
                        labels.insert(label);
                    }
                }
                if (u[i] != root || u[i-1] == "." || labels.contains(i)) continue;
                if (u[i+1] != "." || !u.name(i+2)) u.fail(i, "the input root only permits field reads");
                auto end = i+2;
                const auto read = u.path(end);
                if (assignment(u[end]) || u[end] == "(" || u[end] == "[" || u[i-1] == "&")
                    u.fail(i, "expected a read of an independent field");
                u.replace(i, end, std::string(prefix) + "input" + std::to_string(slot(p.reads, read)));
                i = end-1;
            }
            if (results.empty() && p.forwarding.empty()) u.fail(body, "missing transition result");
            // Presence belongs to the replacement itself. A present null
            // for an optional field must remain distinct from omission.
            const auto box = std::string(prefix) + "replacement_" + name;
            std::string fields, types, arguments;
            for (index k = 0; k < p.writes.size(); ++k) {
                for (const auto& r : results)
                    if (std::ranges::find(r.fields, k, &clause::field) == r.fields.end()) p.conditional.insert(k);
                const auto n = std::to_string(k);
                if (k) { fields += ", "; types += ", "; arguments += ", "; }
                fields += "val v" + n + ": " + (p.conditional.contains(k) ? box + "<F" + n + ">?" : "F" + n);
                types += "F" + n;
                arguments += "typeof(" + root + "." + p.writes[k] + ")";
            }
            if (!types.empty()) { types = "<" + types + ">"; arguments = "<" + arguments + ">"; }
            if (!p.conditional.empty()) u.declarations += "\nstruct " + box + "<T>(val value: T)\n";
            if (p.scalar()) {
                // Convert at computation time even when the caller retains the
                // result. A single unconditional replacement needs no record.
                u.declarations += "\nprivate pure inline fun " + p.record + "<F0>(v0: value F0): F0 = v0\n";
            } else if (p.forwarding.empty()) u.declarations += "\nstruct " + p.record + types + "(" + fields + ")\n";
            // Read arguments are immutable snapshots. In particular a pure
            // producer never loads a mutable class field through an alias.
            std::string parameters = "view " + u.slice(args+4, end_type);
            for (index k = 0; k < p.reads.size(); ++k)
                parameters += ", view " + std::string(prefix) + "input" + std::to_string(k);
            u.replace(args+3, end_type, parameters);
            u.replace(colon, body, "");
            for (const auto& r : results) {
                std::string values;
                auto append = [&](index field, std::string value) {
                    if (!values.empty()) values += ", ";
                    values += "v" + std::to_string(field) + ": " + value;
                };
                for (const auto& item : r.fields) {
                    auto value = u.render(item.first, item.end);
                    if (p.conditional.contains(item.field))
                        value = box + "<typeof(" + root + "." + p.writes[item.field] + ")>(" + value + ")";
                    append(item.field, std::move(value));
                }
                for (auto k : p.conditional)
                    if (std::ranges::find(r.fields, k, &clause::field) == r.fields.end()) append(k, "null");
                u.replace(r.open, r.end, " " + p.record + arguments + "(" + values + ")");
            }
            return u.next(body);
        }

        void resolve_forwarding(std::vector<unit>& units, producers& all) {
            for (;;) {
                producer* unresolved = nullptr;
                bool progress = false;
                for (auto& u : units) {
                    for (auto& [name, p] : all) {
                        if (p.forwarding.empty() || p.file != u.file) continue;
                        auto it = all.find(p.forwarding);
                        if (it == all.end()) u.fail(p.argument, "unknown transition producer");
                        const auto& callee = it->second;
                        if (!callee.forwarding.empty()) { unresolved = &p; continue; }
                        auto arguments = p.root;
                        auto& parameters = u.edits.at(p.parameter).second;
                        for (const auto& path : callee.reads) {
                            const auto count = p.reads.size();
                            const auto input = std::string(prefix) + "input" + std::to_string(slot(p.reads, path));
                            if (count != p.reads.size()) parameters += ", view " + input;
                            arguments += ", " + input;
                        }
                        u.replace(p.argument, p.argument+1, arguments);
                        p.writes = callee.writes;
                        p.conditional = callee.conditional;
                        p.forwarding.clear();
                        progress = true;
                    }
                }
                if (!unresolved) return;
                if (!progress) throw std::invalid_argument("recursive transition forwarding through " + unresolved->name);
            }
        }

        struct replacement {
            std::string field, value, present;
        };
        struct change {
            std::string root;
            paths reads;
            std::vector<replacement> writes;
            std::string pending;
            index since = 0, scope = 0;
            bool consumed = false, preview = false;

            std::string read(const std::string& field) const {
                for (const auto& item : writes)
                    if (item.field == field) return item.value;
                return root + "." + field;
            }
            bool depends(std::string_view field) const {
                for (const auto& read : reads) if (overlaps(field, read)) return true;
                for (const auto& write : writes) if (overlaps(field, write.field)) return true;
                return false;
            }
        };

        struct invocation {
            std::string result, call;
        };

        struct applications {
            unit& u;
            const producers& all;
            std::map<std::string, change, std::less<>> saved;
            std::vector<index> scopes;
            index serial = 0;
            std::map<index, change> applied;
            bool type_check = false, writable_check = false, preview_read = false;

            std::string check_root(const change& c, std::string type = {}) {
                const bool writable = type.empty();
                auto& declared = writable ? writable_check : type_check;
                const auto name = std::string(prefix) + (writable ? "writable" : "type");
                if (!declared) {
                    u.declarations += "\nprivate inline " + std::string(writable ? "" : "pure ") +
                        "fun " + name + "<T>(value: " + (writable ? "mut" : "view") + " T) {}\n";
                    declared = true;
                }
                return name + (writable ? "" : "<" + type + ">") + "(" + c.root + "); ";
            }

            bool modifies(index begin, index end) const {
                const auto before = u[begin-1], after = u[end];
                return assignment(after) || before == "&" || before == "move" || after == "[" || after == "." ||
                    ((after == "+" || after == "-") && u[end+1] == after && !u.newline(end)) ||
                    ((before == "+" || before == "-") && u[begin-2] == before && !u.newline(begin));
            }

            std::string projection(const change& c, index& i) {
                const auto start = i;
                const auto field = u.path(i);
                if (modifies(start, i)) u.fail(start, "a preview is read-only");
                for (const auto& item : c.writes)
                    if (overlaps(item.field, field) && item.field != field)
                        u.fail(start, "read the exact replacement path in a preview");
                // A projected field can be passed to an ordinary function.
                // Preserve its value semantics even for an unchanged field,
                // where substituting root.field would expose a writable place.
                if (!preview_read) {
                    u.declarations += "\nprivate pure inline fun __jvav_transition_read<T>(input: value T): T = input\n";
                    preview_read = true;
                }
                return "__jvav_transition_read(" + c.read(field) + ")";
            }

            // A class handle or local reference can predate the saved result.
            // Track simple alias chains in the enclosing block conservatively.
            auto aliases(const change& c) const {
                std::set<std::string, std::less<>> names{c.root};
                const auto start = u.tokens[scopes.front()-1].mate;
                for (auto j = start+1; j < c.since; ++j) {
                    if (u[j] != "=" || !u.name(j-1) || u[j-2] == "." || !u.name(j+1)) continue;
                    auto end = j+1;
                    const auto path = u.path(end);
                    if (u[end] != ";" && u[end] != "}" && !u.newline(end)) continue;
                    if (names.contains(path)) names.emplace(u[j-1]);
                    else if (names.contains(u[j-1]) && end == j+2) names.insert(path);
                    else if (u[j-2] == "ref" && names.contains(u[j+1]) && end > j+2 &&
                             c.depends(path.substr(u[j+1].size()+1))) names.emplace(u[j-1]);
                }
                return names;
            }

            // Track the path, not the value. Even a write restoring the old
            // bits invalidates a saved dependency. Branches join by union.
            void validate(const change& c, index use) const {
                if (c.consumed) u.fail(use, "transition was already consumed");
                if (c.scope && use >= c.scope) u.fail(use, "transition escaped its scope");
                const auto roots = aliases(c);
                for (auto i = c.since; i < use; ++i) {
                    if (u[i] == "{" && u.next(i) > use &&
                        (u[i-1] == "=" || u[i-1] == "(" || u[i-1] == "," || u.name(i-1) ||
                         (u[i-1] == ")" && !u.newline(i) && u[u.tokens[i-1].mate-1] != "if")))
                        u.fail(use, "a saved transition cannot be captured");
                    if (u[i] == "for" || u[i] == "while" || u[i] == "do") {
                        const auto body = u[i+1] == "(" ? u.next(i+1) : i+1;
                        if (u[body] != "{" || u.next(body) > use) u.fail(use, "a loop cannot replay a saved transition");
                    }
                    // The left side of the current application is not a write yet.
                    if (auto it = applied.find(i); it != applied.end() && roots.contains(it->second.root) && c.pending.empty())
                        for (const auto& w : it->second.writes)
                            if (c.depends(w.field)) u.fail(use, "another transition changed a dependent field");
                    if (!u.name(i) || (i && u[i-1] == ".")) continue;
                    auto end = i;
                    const auto place = u.path(end);
                    if (roots.contains(place) && (u[i-1] == "var" || u[i-1] == "val" || modifies(i, end)))
                        u.fail(use, "root was moved, rebound or mutably accessed");
                    if (!c.pending.empty()) continue;
                    if (roots.contains(place) && (u[end] == ")" || u[end] == "," || u[i-1] == "=")) {
                        if (i < 2 || u[i-1] != "(" || (!all.contains(u[i-2]) && u[i-2] != "transition"))
                            u.fail(use, "root may have escaped through an alias or call");
                    }
                    // A write through an unknown handle may alias the root.
                    const auto dot = place.find('.');
                    const bool argument = (u[i-1] == "," || u[i-1] == ":" || (u[i-1] == "(" && u.name(i-2))) &&
                                          (u[end] == "," || u[end] == ")");
                    const bool reference = u[i-1] == "=" && u[i-3] == "ref";
                    if (dot != std::string::npos && c.depends(place.substr(dot+1)) && (modifies(i, end) || argument || reference))
                        u.fail(use, "a field used by the saved transition may have changed");
                }
            }

            void combine(change& a, const change& b, bool sequential, index at) const {
                if (a.root != b.root) u.fail(at, "transitions have different roots");
                for (const auto& path : b.reads) slot(a.reads, path);
                for (auto item : b.writes) {
                    auto existing = std::ranges::find_if(a.writes, [&](const auto& old) { return overlaps(old.field, item.field); });
                    if (existing == a.writes.end()) a.writes.push_back(std::move(item));
                    else {
                        if (!sequential || existing->field != item.field) u.fail(at, "overlapping transition writes");
                        if (!item.present.empty()) {
                            if (existing->present.empty()) item.present.clear();
                            else item.present = "(" + existing->present + " || " + item.present + ")";
                        }
                        *existing = std::move(item);
                    }
                }
            }

            change compute(index& i, std::string& code, const change* previous = nullptr, std::string_view parameter = {},
                           invocation* parallel = nullptr, bool immediate = false) {
                const auto start = i;
                const auto found = all.find(u[i]);
                if (found == all.end()) u.fail(i, "expected a transition producer");
                const auto& producer = found->second;
                i = u.arguments(start);
                if (u[i] != "(" || !u.name(i+1) || (u[i+2] != "," && u[i+2] != ")"))
                    u.fail(i, "the first argument must name the root");
                if (previous && u[i+1] != parameter) u.fail(i+1, "then must use its input as the next root");
                change c;
                c.root = previous ? previous->root : std::string(u[i+1]);
                c.reads = producer.reads;
                const auto end = u.next(i);
                const auto temp = std::string(prefix) + "result" + std::to_string(serial++);
                auto read = [&](const std::string& path) {
                    if (previous) {
                        for (const auto& w : previous->writes)
                            if (overlaps(w.field, path) && w.field != path) u.fail(start, "overlapping nested paths in then");
                        return previous->read(path);
                    }
                    return c.root + "." + path;
                };
                const auto arg = parallel ? temp + "_root" : c.root;
                if (parallel) {
                    if (!producer.pure) u.fail(start, "parallel_merge requires pure producers");
                    code += "val " + arg + " = " + c.root + "; ";
                }
                auto call = u.slice(start, i) + "(" + arg;
                for (const auto& field : c.reads) call += ", " + (parallel ? arg + "." + field : read(field));
                for (auto j = i+2; j < end-1; ++j) {
                    if (u[j] == c.root || (previous && u[j] == parameter)) u.fail(j, "root may only be supplied once");
                    if (parallel && u[j] != "," && (u[j-1] != "," || (u[j+1] != "," && u[j+1] != ")")))
                        u.fail(j, "bind parallel arguments to local values first");
                }
                call += u.slice(i+2, end);
                const bool fused = immediate && producer.scalar() && u[end] != ".";
                if (parallel) *parallel = {temp, std::move(call)};
                else if (!fused) code += "val " + temp + " = " + call + "; ";
                for (index k = 0; k < producer.writes.size(); ++k) {
                    const auto& field = producer.writes[k];
                    const auto value = producer.scalar() ? (fused ? call : temp) : temp + ".v" + std::to_string(k);
                    if (producer.conditional.contains(k))
                        c.writes.push_back({field, "(" + value + ".has_value ? " + value + "!!.value : " + read(field) + ")", value + ".has_value"});
                    else c.writes.push_back({field, value, {}});
                }
                i = end;
                return c;
            }

            change acquire(index& i, std::string& code, bool borrow = false) {
                const auto it = saved.find(u[i]);
                if (it == saved.end()) return compute(i, code);
                auto& item = it->second;
                validate(item, i);
                if (item.preview) u.fail(i, "a preview cannot be committed");
                if (!item.pending.empty()) {
                    if (item.scope != scopes.back()) u.fail(i, "demand a deferred transition in its declaring block");
                    code += item.pending;
                    item.pending.clear();
                    item.since = i+1;
                }
                if (!borrow) item.consumed = true;
                ++i;
                auto value = item;
                value.consumed = false;
                return value;
            }

            // Parallel execution is explicit. Launch one branch and compute
            // the other locally. Observe the worker even if the caller throws.
            change parallel_pair(index& i, std::string& code) {
                invocation left, right;
                auto result = compute(i, code, nullptr, {}, &left);
                const auto op = i;
                i += 2;
                if (u[i] != "(") u.fail(i, "expected a second transition call");
                const auto end = u.next(i++);
                auto other = compute(i, code, nullptr, {}, &right);
                if (i+1 != end) u.fail(i, "parallel_merge expects one transition call");
                i = end;
                combine(result, other, false, op);
                const auto job = left.result + "_worker";
                code += "val " + job + " = " + library_roles::launch + " { " + left.call + " }; ";
                code += "val " + right.result + " = try { " + right.call +
                        " } catch (__jvav_transition_error) { discard try? " + job + "." + library_roles::join + "(); throw __jvav_transition_error }; ";
                code += "val " + left.result + " = " + job + "." + library_roles::join + "(); ";
                return result;
            }

            change expression(index& i, std::string& code, bool immediate = false) {
                const auto open = u.arguments(i);
                const bool direct = all.contains(u[i]) && u[open] == "(";
                const bool parallel = direct && u[u.next(open)] == "." && u[u.next(open)+1] == "parallel_merge";
                auto result = parallel ? parallel_pair(i, code) :
                    direct ? compute(i, code, nullptr, {}, nullptr, immediate) :
                    acquire(i, code, u[i+1] == "." && u[i+2] == "preview");
                while (u[i] == ".") {
                    const auto op = i;
                    i += 2;
                    if (u[op+1] == "merge" && u[i] == "(") {
                        const auto end = u.next(i++);
                        const auto other = acquire(i, code);
                        if (i+1 != end) u.fail(i, "merge expects one transition");
                        combine(result, other, false, op);
                        i = end;
                    } else if (u[op+1] == "then" && u[i] == "{" && u.name(i+1) && u[i+2] == "-" && u[i+3] == ">") {
                        const auto end = u.next(i);
                        const auto parameter = u[i+1];
                        i += 4;
                        const auto other = compute(i, code, &result, parameter);
                        if (i+1 != end) u.fail(i, "then expects one transition-producing call");
                        combine(result, other, true, op);
                        i = end;
                    } else if (u[op+1] == "preview" && u[i] == "(" && u[i+1] == ")") {
                        i += 2;
                        result.preview = true;
                        break;
                    } else u.fail(op, "expected merge, then or preview");
                }
                return result;
            }

            void check_end(index end) const {
                if (!u[end].empty() && u[end] != "}" && u[end] != ";" && !u.newline(end))
                    u.fail(end, "expected the end of the transition expression");
            }

            index binding(index i) {
                auto eq = i+2;
                const bool prefix = i && u[i-1] == "defer";
                bool deferred = prefix;
                std::string type;
                if (u[eq] == ":") {
                    ++eq;
                    if (u[eq] == "defer") { deferred = true; ++eq; }
                    if (u[eq] != "transition" || !u.name(eq+1)) return i;
                    const auto first = ++eq;
                    while (!u[eq].empty() && u[eq] != "=" && u[eq] != ";" && u[eq] != "}") ++eq;
                    if (u[eq] != "=") u.fail(i, "expected a transition initializer");
                    type = u.slice(first, eq);
                }
                if (u[eq] != "=") return i;
                auto end = eq+1;
                if (u[end] == "defer") { deferred = true; ++end; }
                const auto input = saved.find(u[end]);
                const bool direct = all.contains(u[end]) && (u[end+1] == "(" || u[end+1] == "<");
                if (!direct && (input == saved.end() || input->second.preview)) return i;
                if (scopes.empty() || saved.contains(u[i+1])) u.fail(i, "expected a fresh local transition binding");
                if (deferred && !direct) u.fail(end, "defer requires a new transition call");
                const auto first = end;
                std::string code;
                auto c = expression(end, code);
                if (deferred && u.next(u.arguments(first)) != end)
                    u.fail(first, "defer requires one transition call");
                if (!type.empty() && c.preview) u.fail(i, "a preview is not a transition");
                if (c.preview && u[end] == ".") {
                    code += "val " + std::string(u[i+1]) + " = " + projection(c, ++end);
                } else {
                    check_end(end);
                    c.since = end;
                    c.scope = scopes.back();
                    // Keep the dormant call visible to type checking at the declaration.
                    if (deferred) { c.pending = code; code = "if (false) { " + code + "}"; }
                    if (!type.empty()) code = check_root(c, type) + code;
                    saved.emplace(u[i+1], std::move(c));
                }
                u.replace(prefix ? i-1 : i, end, code.empty() ? ";" : code);
                return end;
            }

            void run() {
                for (index i = 0; i < u.tokens.size();) {
                    if (const auto edit = u.edits.find(i); edit != u.edits.end()) { i = edit->second.first; continue; }
                    if (u[i] == "{") scopes.push_back(u.next(i));
                    if (u[i] == "}") {
                        std::erase_if(saved, [&](const auto& entry) { return entry.second.scope == i+1; });
                        scopes.pop_back();
                    }
                    if (u[i] == "val" && u.name(i+1)) {
                        const auto end = binding(i);
                        if (end != i) { i = end; continue; }
                    }
                    if (u[i] == "transition" && u[i+1] == "(" && u[u.next(i+1)] == "=") {
                        if (scopes.empty() || !u.name(i+2) || u[i+3] != ")") u.fail(i, "expected a named writable root");
                        auto end = i + 5;
                        std::string code;
                        const auto c = expression(end, code, true);
                        if (c.root != u[i+2] || c.preview) u.fail(i, "result does not belong to the application root");
                        check_end(end);
                        applied.emplace(i, c);
                        if (c.writes.empty()) code += check_root(c);
                        for (const auto& w : c.writes) {
                            if (!w.present.empty()) code += "if (" + w.present + ") ";
                            code += c.root + "." + w.field + " = " + w.value + "; ";
                        }
                        u.replace(i, end, "{ " + code + "}");
                        i = end;
                        continue;
                    }
                    if (auto it = saved.find(u[i]); it != saved.end() && u[i-1] != ".") {
                        auto& c = it->second;
                        validate(c, i);
                        auto end = i+1;
                        if (!c.preview && u[end] == "." && u[end+1] == "preview" && u[end+2] == "(" && u[end+3] == ")") end += 4;
                        else if (!c.preview) u.fail(i, "a saved transition must be applied, composed or previewed");
                        if (!c.pending.empty() || u[end] != ".") u.fail(i, "bind the preview before reading it");
                        if (u[i-1] == "&" || u[i-1] == "move") u.fail(i, "a preview is read-only");
                        auto value = projection(c, ++end);
                        u.replace(i, end, std::move(value));
                        i = end;
                        continue;
                    }
                    ++i;
                }
            }
        };
    }

    transition_sources lower_transitions(std::span<std::string_view> sources, std::span<const std::string> filenames) {
        transition_sources storage;
        if (std::ranges::none_of(sources, [](auto s) { return s.contains("transition"); })) return storage;
        std::vector<unit> units;
        producers all;
        for (index f = 0; f < sources.size(); ++f) {
            if (!sources[f].contains("transition") && !sources[f].contains("preview")) continue;
            unit u(f, sources[f], filenames[f]);
            for (index i = 0; i < u.tokens.size();) {
                if (u[i] == "fun") i = declare(u, i, all);
                else ++i;
            }
            if (!u.edits.empty() || std::ranges::any_of(u.tokens, [](const auto& t) { return t.text == "transition" || t.text == "preview"; }))
                units.push_back(std::move(u));
        }
        if (all.empty()) return storage;
        resolve_forwarding(units, all);
        for (auto& u : units) {
            for (index i = 0; i < u.tokens.size(); ++i)
                if (u.name(i) && u[i].starts_with(prefix)) u.fail(i, "reserved transition implementation name");
            applications{u, all}.run();
            if (!u.edits.empty()) storage.emplace(u.file, u.finish());
        }
        for (const auto& [file, text] : storage) sources[file] = text;
        return storage;
    }
}
