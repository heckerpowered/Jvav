"""Generate the offline API index from the sources bundled by Mamba."""

import argparse
import json
import re
from pathlib import Path


def bundled_files(root):
    # Same list as the front end, including the two generated header groups.
    cmake = (root / 'src/mamba/CMakeLists.txt').read_text(encoding='utf-8')
    block = re.search(r'foreach\(module IN ITEMS\s+([^)]*)\)\s+set\(source "[^"]*/stdlib/', cmake)
    if not block:
        raise ValueError('Cannot locate the Mamba standard library list')
    library = root / 'src/stdlib'
    for name in re.sub(r'#.*', '', block[1]).split():
        if name == '${windows_modules}':
            for part in ('', 'headers', 'wdk'):
                yield from sorted((library / 'system/windows' / part).glob('*.jvav'))
        elif name == '${system_modules}':
            platforms = re.search(r'foreach\(platform IN ITEMS ([^)]+)\)', cmake)[1]
            for platform in platforms.split():
                yield from sorted((library / 'system' / platform / 'headers').rglob('*.jvav'))
        elif name == '${wasm_runtime}':
            # Runtime support files have no public API.
            continue
        elif '$' in name:
            raise ValueError(f'Unrecognized module group {name}')
        else:
            yield library / (name + '.jvav')


# Brackets in comments and literals must not affect declaration scopes.
LEX = re.compile(r'''//[^\n]*|/\*.*?\*/|c?"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\w+|=>|->|==|!=|<=|>=|[^\s]|\n''', re.S)
TYPES = {'enum', 'struct', 'class', 'interface', 'architecture'}
KINDS = TYPES | {'fun', 'operator', 'using', 'val', 'var', 'type', 'ref', 'instruction', 'concept', 'register', 'address_space'}
BRACKETS = {'(': ')', '[': ']', '{': '}'}


def join_comment(comment):
    lines = [re.sub(r'^\s*\* ?', '', line).strip() for line in comment[3:-2].splitlines()]
    paragraphs = re.split(r'\n{2,}', '\n'.join(lines).strip())
    return '\n\n'.join(' '.join(paragraph.splitlines()) for paragraph in paragraphs)


class Source:
    """Read declaration scopes without evaluating expressions or entering function bodies."""

    def __init__(self, path, library):
        self.text = path.read_text(encoding='utf-8-sig')
        self.file = path.relative_to(library).as_posix()
        target = re.match(r'// jvav:target (\w+)', self.text)
        self.target = target[1] if target else ''
        self.tokens = []
        self.positions = []
        self.lines = []
        self.end = {}
        stack = []
        line = 1
        for match in LEX.finditer(self.text):
            tok = match[0]
            if tok.startswith('/**') or not tok.startswith(('//', '/*')):
                i = len(self.tokens)
                if tok in BRACKETS:
                    stack.append(i)
                if tok in BRACKETS.values():
                    start = stack.pop()
                    if BRACKETS[self.tokens[start]] != tok:
                        raise ValueError(f'Unbalanced delimiter in {path}:{line}')
                    self.end[start] = i
                self.tokens.append(tok)
                self.positions.append(match.start())
                self.lines.append(line)
            line += tok.count('\n')
        if stack:
            raise ValueError(f'Unclosed delimiter in {path}')
        self.positions.append(len(self.text))
        self.tokens.extend(['\n', '\n'])

    def span(self, start, stop):
        raw = self.text[self.positions[start]:self.positions[stop]]
        return ' '.join(row.strip() for row in raw.splitlines()).strip()

    def split_items(self, start, stop):
        depth = 0
        i = start
        while i <= stop:
            if i == stop or (self.tokens[i] == ',' and depth == 0):
                while start < i and self.tokens[start] == '\n':
                    start += 1
                if start < i:
                    yield start, i
                start = i + 1
            elif self.tokens[i] in ('<', '>'):
                depth += 1 if self.tokens[i] == '<' else -1
            i = self.end.get(i, i) + 1

    def record(self, name, kind, signature, doc, start):
        return [name, kind, signature, doc, self.file, self.lines[start], self.target]

    def members(self, owner, start, stop, enum=False):
        for member_start, member_end in self.split_items(start, stop):
            doc = ''
            if self.tokens[member_start].startswith('/**'):
                doc = join_comment(self.tokens[member_start])
                member_start += 1
                while member_start < member_end and self.tokens[member_start] == '\n':
                    member_start += 1
            if member_start >= member_end:
                continue
            signature = self.span(member_start, member_end)
            if enum:
                yield self.record(owner + '.' + self.tokens[member_start], 'case', signature, doc, member_start)
            else:
                field = re.match(r'(?:mut )?(?:val|var) (\w+)', signature)
                if field:
                    yield self.record(owner + '.' + field[1], 'field', signature, doc, member_start)

    def declarations(self, start, stop, owner='', linkage=''):
        tokens = self.tokens
        i = start
        doc = ''
        while i < stop:
            if tokens[i] == '\n':
                i += 1
                continue
            if tokens[i].startswith('/**'):
                doc = join_comment(tokens[i])
                i += 1
                continue

            # Locate the header and skip nested delimiters before classifying the declaration.
            first = i
            body = args = keyword = assignment = None
            generic_depth = 0
            while i < stop:
                token = tokens[i]
                if token == '\n':
                    if i == first + 3 and tokens[first:i] == ['[', 'primitive', ']'] and tokens[i+1] != 'namespace':
                        i += 1
                        continue
                    if (tokens[i - 1] not in (',', '=', ':', '->', '&&', '||', '+', '|')
                            and tokens[i + 1] not in ('where', 'requires', 'ensures', '{')):
                        break
                elif token == '{':
                    if assignment is None:
                        body = i
                        break
                elif token == '(' and args is None and assignment is None:
                    if tokens[i-1] not in ('friend', 'instruction', 'alignas'):
                        args = i
                elif token in ('<', '>') and args is None and keyword is not None and tokens[keyword] != 'operator':
                    generic_depth = max(0, generic_depth + (1 if token == '<' else -1))
                elif token == '=' and assignment is None and not generic_depth:
                    if keyword is None or tokens[keyword] != 'operator' or args is not None:
                        assignment = i
                elif token in KINDS and keyword is None and assignment is None:
                    keyword = i
                    if token == 'concept' and tokens[i+1] == 'interface':
                        keyword += 1
                i = self.end.get(i, i) + 1
            header_end = i
            i = self.end[body] + 1 if body is not None else i + 1
            description, doc = doc, ''

            if tokens[first] in ('namespace', 'import'):
                continue
            modifiers_end = keyword if keyword is not None else (args or header_end)
            modifiers = tokens[first:modifiers_end]
            if any(word in modifiers for word in ('private', 'protected', 'internal')):
                continue
            if assignment is not None and tokens[assignment + 1] == 'delete':
                continue

            if keyword is None and body is not None and tokens[first] == 'extern':
                yield from self.declarations(body + 1, self.end[body], owner, self.span(first, body) + ' ')
                continue
            if keyword is None:
                if not owner or args is None or tokens[args-1] != owner.split('.')[-1]:
                    continue
                kind, name = 'constructor', tokens[args-1]
                if '~' in modifiers:
                    kind, name = 'destructor', '~' + name
                header_end = self.end[args] + 1
            else:
                kind = tokens[keyword]
                index = keyword + 1
                if kind == 'instruction' and tokens[index] == '(':
                    index = self.end[index] + 1
                if kind == 'operator':
                    if tokens[index] == '(' and tokens[index+1] == ')':
                        args = index + 2
                    name = ('operator ' + self.span(index, args or header_end)).rstrip()
                elif kind in ('fun', 'val', 'var', 'ref'):
                    name = tokens[index]
                    for j in range(index + 1, args or header_end):
                        if tokens[j] in (':', '=', 'where', 'get', 'set'):
                            break
                        if tokens[j] == '.' and re.fullmatch(r'\w+', tokens[j+1]):
                            name += '.' + tokens[j+1]
                else:
                    name = tokens[index]

            if name.startswith('__'):
                continue
            keep_initializer = kind in ('using', 'concept') or (kind == 'val' and 'constexpr' in modifiers)
            if assignment is not None and not keep_initializer:
                header_end = assignment
            name = owner + '.' + name if owner else name
            yield self.record(name, kind, linkage + self.span(first, header_end), description, first)

            if kind in TYPES:
                if args is not None:
                    yield from self.members(name, args + 1, self.end[args])
                if body is not None:
                    end = self.end[body]
                    if kind == 'enum':
                        yield from self.members(name, body + 1, end, enum=True)
                    else:
                        yield from self.declarations(body + 1, end, name)


def generate(root, output):
    library = root / 'src/stdlib'
    # Prefer the language server's wording when it has a translation for this exact comment.
    translations = json.loads(Path(__file__).with_name('zh-CN.json').read_text(encoding='utf-8'))
    catalog = json.loads((library / 'locales/zh-CN.json').read_text(encoding='utf-8'))
    translations.update(catalog.get('documentation', {}))
    modules = {}
    for path in bundled_files(root):
        source = Source(path, library)
        match = re.search(r'^namespace\s+(std\.[\w.]+)', source.text, re.M)
        if not match or 'detail' in match[1].split('.'):
            continue
        records = modules.setdefault(match[1], [])
        for row in source.declarations(0, len(source.tokens)-2):
            documentation = row[3]
            if documentation in translations:
                row.append(translations[documentation])
            records.append(row)
    modules = {key: sorted(values, key=lambda r: r[0].casefold()) for key, values in sorted(modules.items()) if values}
    if not modules:
        raise ValueError('No API declarations found')
    output.parent.mkdir(parents=True, exist_ok=True)
    # One file works over file:// as well as HTTP. Keep platform bindings out of
    # the initial document and load them only on the reference page.
    serialized = json.dumps(modules, ensure_ascii=False, separators=(',', ':\n'))
    output.write_text('window.jvavLibrary = ' + serialized + ';\n', encoding='utf-8')
    print(f'Generated {len(modules)} namespaces and {sum(map(len, modules.values()))} declarations in {output}')


if __name__ == '__main__':
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, default=root, help='Jvav checkout supplying the compiler and library')
    parser.add_argument('--output', type=Path, default=root / 'docs/website/api/library.js')
    args = parser.parse_args()
    generate(args.root, args.output)
