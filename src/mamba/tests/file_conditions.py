"""Check control-dependent file operations without executing generated programs."""

from pathlib import Path
import subprocess
import sys
import tempfile

compiler = Path(sys.argv[1]).resolve()
warning = "This file operation depends on an exists() check of the same path."

cases = [
    ('direct', 'if (file.exists(name)) discard file.read_text(name)', 1),
    ('negative', 'if (!file.exists(name)) file.write_text(name, "hello")', 1),
    ('else', 'if (file.exists(name)) {} else file.write_text(name, "hello")', 1),
    ('saved', 'val found = file.exists(name)\nif (found) discard file.read_text(name)', 1),
    ('alias', 'val other = name\nif (file.exists(name)) discard file.read_text(other)', 1),
    ('literal', 'if (file.exists("same")) discard file.read_text("same")', 1),
    ('and', 'if (file.exists(name) && flag) discard file.read_text(name)', 1),
    ('short_circuit', 'if (file.exists(name) && file.read_text(name) == "") discard flag', 1),
    ('false_or', 'if (file.exists(name) || flag) {} else file.write_text(name, "hello")', 1),
    ('nested', 'if (file.exists(name)) { if (flag) discard file.read_text(name) }', 1),
    ('loop', 'while (file.exists(name)) { discard file.read_text(name)\nbreak }', 1),
    ('guard', 'if (!file.exists(name)) return\ndiscard file.read_text(name)', 1),
    ('guard_else', 'if (file.exists(name)) {} else return\ndiscard file.read_text(name)', 1),
    ('comparison', 'if (file.exists(name) == false) file.write_text(name, "hello")', 1),
    ('named_arguments', 'if (file.exists(name)) file.write_text(text: "hello", name: name)', 1),
    ('plain_check', 'discard file.exists(name)', 0),
    ('display', 'if (file.exists(name)) discard flag', 0),
    ('different', 'if (file.exists(name)) discard file.read_text(second)', 0),
    ('different_literal', 'if (file.exists("one")) discard file.read_text("two")', 0),
    ('after_merge', 'if (file.exists(name)) {}\ndiscard file.read_text(name)', 0),
    ('or', 'if (file.exists(name) || flag) discard file.read_text(name)', 0),
    ('not_and', 'if (file.exists(name) && flag) {} else discard file.read_text(name)', 0),
    ('mutation', 'var other = name\nif (file.exists(other)) { other = second\ndiscard file.read_text(other) }', 0),
    ('unreachable', 'return\nif (file.exists(name)) discard file.read_text(name)', 0),
    ('false_branch', 'if (false) { if (file.exists(name)) discard file.read_text(name) }', 0),
    ('deferred', 'if (file.exists("same")) { val later = { -> file.read_text("same") }\ndiscard later }', 0),
    ('suppressed', '[shutup(check_then_act)] if (file.exists(name)) discard file.read_text(name)', 0),
]

with tempfile.TemporaryDirectory() as directory:
    path = Path(directory) / 'conditions.jvav'
    for name, body, count in cases:
        path.write_text('import std.io.filesystem\nfun example(name: string_view, second: string_view, flag: bool) {\n' + body + '\n}\n', encoding='utf-8')
        result = subprocess.run([compiler, '--locale', 'en', path], capture_output=True, text=True, timeout=60)
        output = result.stdout + result.stderr
        assert result.returncode == 0, (name, output)
        assert output.count(warning) == count, (name, count, output)
    # A user API with the same names must not acquire filesystem semantics.
    path.write_text('class custom { static fun exists(name: string_view): bool = true\nstatic fun read_text(name: string_view): string = "ok" }\nfun example(name: string_view) { if (custom.exists(name)) discard custom.read_text(name) }\n', encoding='utf-8')
    result = subprocess.run([compiler, '--locale', 'en', path], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    assert warning not in result.stderr, result.stderr
print(f'File condition checks passed ({len(cases) + 1} cases)')
