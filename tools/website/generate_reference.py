"""Export the bilingual draft clauses for the offline reference. Run from any directory."""
import argparse
import html
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ESCAPES = {'textbackslash': '\\', 'textasciicircum': '^', 'textasciitilde': '~', 'leq': '≤', 'le': '≤', 'geq': '≥', 'equiv': '≡', 'ne': '≠', 'pi': 'π', 'rightarrow': '→', 'lfloor': '⌊', 'rfloor': '⌋', 'lceil': '⌈', 'rceil': '⌉', 'max': 'max', 'min': 'min', 'string': ''}
TAGS = {'code': 'code', 'texttt': 'code', 'textbf': 'strong', 'emph': 'em', 'mathit': 'i', 'text': 'span', 'mbox': 'span'}


def expand(root, name):
    source = (root / (name + '.tex')).read_text(encoding='utf-8')
    def include(match):
        path = match[1]
        # The declaration directory is generated from stdlib, independently of the draft.
        if path.startswith('chapters/generated/'):
            return '' if path != 'chapters/generated/index' else r'\modules'
        return expand(root, path)
    return re.sub(r'^\\input\{([^}]+)\}', include, source, flags=re.M)


def inline(source):
    # Parse balanced macro arguments before escaping text. Listings bypass this parser.
    pos = 0

    def group():
        nonlocal pos
        parts = []
        while pos < len(source):
            c = source[pos]
            pos += 1
            if c == '}':
                break
            if c == '{':
                parts.append(group())
            elif c == '$':
                end = source.index('$', pos)
                math = re.sub(r'\^(\d|[A-Z]|\{[^}]+\})', r'\\sup{\1}', source[pos:end])
                math = re.sub(r'_(\d)', r'\\sub{\1}', math)
                parts.append('<i class="math">' + inline(math) + '</i>')
                pos = end + 1
            elif c == '\\':
                cmd = re.match(r'[A-Za-z]+|.', source[pos:])[0]
                pos += len(cmd)
                if not cmd.isalpha():
                    parts.append(html.escape(cmd, quote=False))
                    continue
                if cmd in ESCAPES:
                    parts.append(ESCAPES[cmd])
                    continue

                if cmd == 'hyperref':
                    end = source.index(']', pos)
                    target = source[pos+1:end]
                    pos = end + 1
                if source[pos:pos+1] != '{':
                    raise ValueError(source)
                pos += 1
                arg = group()

                if cmd == 'clause':
                    parts.append(f'<a href="?clause={arg}">[{arg}]</a>')
                elif cmd == 'issue':
                    parts.append(f'<a href="?issue={arg}">{arg}</a>')
                elif cmd == 'ref':
                    number = arg.split(':')[-1]
                    parts.append(f'<a href="?chapter={number}">{number}</a>')
                elif cmd == 'hyperref':
                    module = re.fullmatch(r'libns:(std\.[\w.]+)', target)
                    if module:
                        parts.append(f'<a href="?module={module[1]}">{arg}</a>')
                        continue
                    ref = re.fullmatch(r'par:([a-z.]+):(\d+)', target)
                    if not ref:
                        raise ValueError(target)
                    parts.append(f'<a href="?clause={ref[1]}#p{ref[2]}">{arg}</a>')
                elif cmd == 'pmod':
                    parts.append(' (mod ' + arg + ')')
                else:
                    tag = cmd if cmd in ('sup', 'sub') else TAGS[cmd]
                    parts.append(f'<{tag}>{arg}</{tag}>')
            else:
                parts.append(html.escape(c, quote=False))
        return ''.join(parts)

    return group()


def body(source, zh):
    result, issues = [], []
    number = 0
    lines = iter(source.strip().splitlines())
    for line in lines:
        line = line.strip()
        if not line or line.startswith(('%', r'\clausebreak')):
            continue
        if line.startswith(r'\begin{lstlisting}'):
            code = []
            for row in lines:
                if row.startswith(r'\end{lstlisting}'):
                    break
                code.append(html.escape(row, quote=False))
            result.append('<pre tabindex="0"><code>' + '\n'.join(code) + '</code></pre>')
        elif line.startswith(r'\begin{drafttable}'):
            table = []
            for row in lines:
                if row.startswith(r'\end{drafttable}'):
                    break
                row = row.replace(r'\midrule', '').strip().removesuffix('\\\\')
                if not row.strip():
                    continue
                cell = 'td' if table else 'th'
                cells = ''.join(f'<{cell}>{inline(x.strip())}</{cell}>' for x in re.split(r'(?<!\\)&', row))
                table.append('<tr>' + cells + '</tr>')
            result.append('<div class="rule-table" tabindex="0"><table>' + ''.join(table) + '</table></div>')
        elif line.startswith(r'\pnum'):
            number += 1
            result.append(f'<p id="p{number}"><a class="para" href="#p{number}">{number}</a>' + inline(line[5:].strip()) + '</p>')
        elif line.startswith(r'\question'):
            key, title, question = line[10:-1].split('}{', 2)
            issues.append(key)
            result.append(f'<p id="{key}"><a href="?issue={key}">{key}</a> <strong>{inline(title)}</strong>　{inline(question)}</p>')
        elif line.startswith((r'\example{', r'\note{')):
            if line.startswith(r'\example'):
                label = '示例' if zh else 'Example'
            else:
                label = '注' if zh else 'Note'
            result.append('<p class="aside"><b>' + label + '</b> ' + inline(line[line.index('{')+1:-1]) + '</p>')
        elif line == r'\[':
            # The sparse update rule uses a two-case display.
            formula = []
            for row in lines:
                if row.strip() == r'\]':
                    break
                if '&' in row:
                    formula.append(inline(row.split('&')[0].strip().replace('_0', '₀')))
            if len(formula) != 2:
                raise ValueError(source)
            conditions = ('p ∈ dom(W)', 'p ∉ dom(W)')
            result.append('<pre>' + '\n'.join(f'S₁[p] = {v:<8}  {cond}' for v,cond in zip(formula,conditions)) + '</pre>')
        elif line == r'\modules':
            result.append('<p><a href="?view=modules">' + ('浏览全部模块' if zh else 'Browse all modules') + ' →</a></p>')
        else:
            result.append('<p>' + inline(line) + '</p>')
    return ''.join(result), issues


def chapters(root, zh):
    source = expand(root, 'J0001R1-zh-CN' if zh else 'J0001R1')
    chapters = []
    for topic in source.split(r'\topic{')[1:]:
        title, content = topic.split('}', 1)
        lead = re.search(r'^\\lead\{(.*)\}$', content.split(r'\begin{draftclause}', 1)[0], re.M)
        clauses = []
        for match in re.finditer(r'\\begin\{draftclause\}\{([^}]+)\}\{([^}]+)\}(.*?)\\end\{draftclause\}', content, re.S):
            heading, key, raw = match.groups()
            markup, issues = body(raw, zh)
            clauses.append(dict(key=key, title=heading, html=markup, issues=issues))
        chapters.append(dict(title=title, lead=inline(lead[1]) if lead else '', clauses=clauses))
    return chapters


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, default=ROOT, help='Jvav checkout supplying docs/draft')
    parser.add_argument('--output', type=Path, default=ROOT / 'docs/website')
    args = parser.parse_args()
    for zh in (False, True):
        data = chapters(args.root / 'docs/draft', zh)
        output = args.output / ('zh' if zh else '') / 'reference/rules.js'
        output.parent.mkdir(parents=True, exist_ok=True)
        output.write_text('window.jvavRules = ' + json.dumps(data, ensure_ascii=False, indent=2) + ';\n', encoding='utf-8')
        print(output, len(data), 'chapters,', sum(len(c['clauses']) for c in data), 'clauses')

