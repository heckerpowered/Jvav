"""Check incremental publication, source notes and suppression of file checks."""

from completion import Editor, main

source = '''import std.io.filesystem
fun example(name: string_view, other: string_view) {
    if (file.exists(name)) discard file.read_text(name)
}
'''

editor = Editor()
try:
    for text, expected in [
        (source, 1),
        (source.replace('read_text(name)', 'read_text(other)'), 0),
        (source, 1),
        (source.replace('if (file.exists(name))', '[shutup(check_then_act)] if (file.exists(name))'), 0),
        (source, 1),
        (source.replace('if (file.exists(name))', 'discard file.exists(name)\n'), 0),
        (source, 1),
    ]:
        editor.edit(main, text)
        editor.query('hover', 'example')
        issues = editor.diagnostics[main, editor.versions[main]]
        assert not [issue for issue in issues if issue['severity'] == 1], issues
        warnings = [issue for issue in issues if issue.get('code') == 'check-then-act']
        assert len(warnings) == expected, warnings
        for issue in warnings:
            assert issue['severity'] == 2, issue
            assert issue['range']['start']['line'] == 2, issue
            assert issue['relatedInformation'][0]['location']['uri'] == main, issue
            assert issue['relatedInformation'][0]['location']['range']['start']['line'] == 2, issue
finally:
    editor.close()
print('Incremental file condition diagnostics passed')
