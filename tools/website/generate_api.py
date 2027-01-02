"""Generate the public API reference from the sources bundled by Mamba."""

import argparse
import json
import re
from pathlib import Path


def bundled_files(root):
    # Same list as the front end, including the two generated header groups.
    cmake = (root / 'src/stdlib/detail/modules.cmake').read_text(encoding='utf-8')
    library = root / 'src/stdlib'
    for name in (library / 'detail/modules.tsv').read_text(encoding='utf-8').splitlines():
        if not name or name.startswith('#'):
            continue
        if name == '@windows_modules':
            for part in ('', 'headers', 'wdk'):
                yield from sorted((library / 'system/windows' / part).glob('*.jvav'))
        elif name == '@system_modules':
            platforms = re.search(r'foreach\(platform IN ITEMS ([^)]+)\)', cmake)[1]
            for platform in platforms.split():
                yield from sorted((library / 'system' / platform / 'headers').rglob('*.jvav'))
        elif name == '@wasm_runtime':
            # Runtime support files have no public API.
            continue
        elif name.startswith('@'):
            raise ValueError(f'Unrecognized module group {name}')
        else:
            for stem in name.split('\t')[1].split():
                yield library / (stem + '.jvav')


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
        guard = re.match(r'#if ([^\n]+)\n', self.text)
        self.target = ''
        if guard:
            self.target = re.sub(r'^target\.(\w+)$', r'\1', guard[1])
            # Hide the directives from the declaration scanner, retaining source lines.
            self.text = '\n' + self.text[guard.end():].removesuffix('#endif\n')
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


# Some modules share declarations between library files without exposing a
# supported application interface. Keep public OS bindings and intrinsics.
IMPLEMENTATION_MODULES = {
    'std.concurrency.atomic.representation', 'std.concurrency.completion',
    'std.cryptography.storage', 'std.io.filesystem.syntax',
    'std.network.worker',
    'std.system.host', 'std.testing.runner', 'std.text.unicode.data',
}

# In mixed namespaces select the public entry points, including their members
# and overloads. Platform adapters and protocol state machines live beside them.
PUBLIC_ROOTS = {
    'std.memory.pages': {'map_pages', 'try_map_pages', 'unmap_pages', 'page_bytes'},
    'std.memory.resource': {'heap', 'try_allocate_bytes', 'allocation_starts_zeroed'},
    'std.network': {
        'dns', 'dns_answer', 'dns_record', 'host_name', 'ip_address', 'ip_addresses',
        'dns_client', 'dns_packet', 'dns_packet_question', 'dns_resource_record',
        'dns_hinfo', 'dns_rp', 'dns_naptr', 'dns_uri', 'dns_mx', 'dns_srv', 'dns_soa', 'dns_caa', 'dns_service_parameter', 'dns_service_binding',
        'ip_endpoint', 'ipv4', 'ipv6', 'network_error', 'network_interface',
        'interface_kind', 'link_duplex', 'link_state', 'interface_address',
        'local_port', 'remote_port', 'mac_address', 'network_route', 'neighbor_state',
        'network_neighbor', 'network_statistics', 'dns_configuration', 'connectivity',
        'network_connectivity', 'network_change_kind', 'network_change', 'network_watcher',
        'ipv6_field', 'ipv6_packet_info', 'ipv6_control', 'ipv6_controls', 'ipv6_message',
        'control_record', 'cmsg_nxthdr', 'cmsg_len', 'cmsg_space', 'icmp6_filter',
        'local', 'local_credentials', 'local_socket', 'local_listener',
        'pipe', 'pipe_reader', 'pipe_writer', 'socket_pair', 'paired_socket',
        'connect_tcp', 'connect_tcp_async', 'tcp', 'tcp_listener',
        'network', 'network_access', 'network_stack', 'stack_tcp', 'stack_udp',
        'ip_link', 'ip_transmission', 'ip_protocol_socket', 'ethernet_link', 'ethernet_adapter',
        'ethernet_pair', 'ethernet_switch', 'virtual_ethernet',
        'quic', 'quic_transport', 'quic_listener', 'quic_stream', 'network_path',
        'http', 'https', 'http_url', 'https_url', 'url', 'url_builder',
        'http_transport', 'http_event_kind', 'http_event', 'http_trace',
        'http_body_stream', 'http_client', 'http_protocol', 'http_request', 'http_response',
        'http_stream_response', 'request_headers', 'send', 'send_async',
        'http_context', 'http_router', 'http_server', 'http_server_error',
        'server_request', 'server_response', 'listen_http', 'listen_https',
        'certificates', 'tls_client', 'tls_listener', 'tls_options', 'tls_server', 'tls_stream',
    },
    'std.network.udp': {'udp_datagram', 'udp_socket', 'udp_packet', 'udp_send_result', 'udp_receive_result'},
    'std.system.command_line': {'arguments', 'argument_error'},
    'std.system.dynamic_library': {'dynamic_library', 'library_error', 'library_symbol'},
    'std.system.signal': {'signal_listener', 'signal_error', 'system_signal'},
}

IMPLEMENTATION_NAMES = {
    'std.concurrency.thread': {'pool_item', 'pool_state'},
    'std.io': {
        'socket_transfer', 'wasm_radix_text', 'line_storage',
        'device_print_buffer', 'file_print_buffer', 'memory_print_buffer', 'process_print_buffer',
        'stream_print_buffer', 'tcp_print_buffer', 'drain_print_buffer', 'write_print_chunk',
        'print_buffered', 'print_to_stream', 'print_unbuffered_nolock', 'print_one_nolock',
    },
    'std.io.file': {'mapped_file.mapping', 'output_file.owner', 'output_file.slot'},
    'std.network': {'http_body_stream.http_body_stream', 'tls_stream.transport', 'tls_stream.state'},
    'std.network.tcp': {
        'tcp_socket.handle', 'tcp_socket.read_pending', 'tcp_socket.write_pending',
        'tcp_listener.handle', 'tcp_listener.accept_pending',
    },
    'std.network.websocket': {'check_upgrade'},
}


def public_declarations(module, rows, modules):
    # std.device is a public package. Other modules use a nested device
    # namespace to hide their host adapters behind portable declarations.
    if module in IMPLEMENTATION_MODULES or 'device' in module.split('.')[2:]:
        return
    roots = PUBLIC_ROOTS.get(module)
    hidden = IMPLEMENTATION_NAMES.get(module, ())
    for row in rows:
        name, kind, signature, _, source = row[:5]
        root = name.partition('.')[0]
        if roots is not None and root not in roots:
            continue
        if name.startswith('jvav_') or root in hidden or name in hidden:
            continue
        # Expose file_info and file_kind under their public aliases, including
        # the fields, methods and enumerators declared in the device layer.
        if kind == 'using' and signature == f'using {name} = {module}.device.{name}':
            for member in modules[module + '.device']:
                if member[0].partition('.')[0] == name:
                    yield member
            continue
        yield row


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
    write_index(modules, output)


def write_index(modules, output):
    public = {}
    for module, rows in sorted(modules.items()):
        entries = sorted(public_declarations(module, rows, modules), key=lambda r: r[0].casefold())
        if entries:
            public[module] = entries
    if not public:
        raise ValueError('No API declarations found')
    output.parent.mkdir(parents=True, exist_ok=True)
    # One file works over file:// as well as HTTP. Keep platform bindings out of
    # the initial document and load them only on the reference page.
    serialized = json.dumps(public, ensure_ascii=False, separators=(',', ':\n'))
    output.write_text('window.jvavLibrary = ' + serialized + ';\n', encoding='utf-8')
    print(f'Generated {len(public)} namespaces and {sum(map(len, public.values()))} declarations in {output}')


if __name__ == '__main__':
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, default=root, help='Jvav checkout supplying the compiler and library')
    parser.add_argument('--output', type=Path, default=root / 'docs/website/api/library.js')
    args = parser.parse_args()
    generate(args.root, args.output)
