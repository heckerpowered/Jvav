"""Build the portable Unicode tables from a local ICU 78 common library."""
import ctypes as c
from pathlib import Path
import sys


def tables(path):
    lib = c.CDLL(path)
    status = c.c_int32()
    version = (c.c_uint8 * 4)()
    lib.u_getUnicodeVersion_78(version)
    if tuple(version) != (17, 0, 0, 0):
        raise ValueError('Expected Unicode 17.0.0')
    prop = lib.u_getIntPropertyValue_78
    prop.argtypes = [c.c_int32, c.c_int]
    nfc = lib.unorm2_getNFCInstance_78
    nfkc = lib.unorm2_getNFKCInstance_78
    nfkc.restype = nfc.restype = c.c_void_p
    canonical = c.c_void_p(nfc(c.byref(status)))
    compatibility = c.c_void_p(nfkc(c.byref(status)))
    if status.value > 0:
        raise ValueError(status.value)
    raw = lib.unorm2_getRawDecomposition_78
    combine = lib.unorm2_composePair_78
    units = (c.c_uint16 * 64)()
    ranges, index, mappings, pairs = [], [], [], []
    previous = None
    for cp in range(0x110000):
        # CCC, extended pictographic, Indic conjunct break and grapheme break.
        bits = (prop(cp, 0x1002) << 8) | (prop(cp, 64) << 7) | (prop(cp, 0x101A) << 5) | prop(cp, 0x1012)
        if previous != bits:
            ranges.append(f'{cp:06x}{bits:04x}')
            previous = bits
        kind = prop(cp, 0x1003)
        if not kind or 0xac00 <= cp <= 0xd7a3:
            continue
        n = raw(compatibility, cp, units, len(units), c.byref(status))
        if status.value > 0 or not 0 < n < 64:
            raise ValueError((cp, status.value, n))
        values = list(map(ord, bytes(units)[:n * 2].decode('utf-16-le' if sys.byteorder == 'little' else 'utf-16-be')))
        index.append(f'{cp:06x}{len(mappings):06x}{len(values) | (128 if kind != 1 else 0):02x}')
        mappings.extend(f'{v:06x}' for v in values)
        if kind == 1 and len(values) == 2 and combine(canonical, *values) == cp:
            pairs.append(f'{values[0]:06x}{values[1]:06x}{cp:06x}')
    return dict(properties=ranges, decompositions=index, scalars=mappings, compositions=sorted(pairs))


def indexed_tables(source, path):
    """Intern pages and records. Every index points to the first code unit of a record."""
    mappings = {int(row[:6], 16): (int(row[12:], 16), int(row[6:12], 16)) for row in source['decompositions']}
    changes = {int(row[:6], 16): int(row[6:], 16) for row in source['properties']}
    # UCHAR_NFD/NFKD/NFC/NFKC_QUICK_CHECK in ICU 78. A result of
    # UNORM_NO or UNORM_MAYBE needs full normalization. UNORM_YES
    # still requires checking canonical order between adjacent scalars.
    prop = c.CDLL(path).u_getIntPropertyValue_78
    prop.argtypes = [c.c_int32, c.c_int]
    records, blocks = {}, {}
    pages, entries, attributes = [], [], []
    for base in range(0, 0x110000, 128):
        block = []
        for cp in range(base, base + 128):
            if cp in changes:
                bits = changes[cp]
            flags, offset = mappings.get(cp, (0, 0))
            # Share the combining class unit with four quick-check bits.
            check = sum((prop(cp, 0x100c + i) != 1) << (8 + i) for i in range(4))
            row = bits & 255, (bits >> 8) | check, flags, offset
            if row not in records:
                records[row] = len(attributes)
                attributes.extend(row)
            block.append(records[row])
        key = tuple(block)
        if key not in blocks:
            blocks[key] = len(entries)
            entries.extend(block)
        pages.append(blocks[key])
    yield 'character_pages', 16, pages
    yield 'character_entries', 16, entries
    yield 'character_details', 16, attributes
    yield 'mapped_scalars', 32, [int(row, 16) for row in source['scalars']]

    # Open addressing. Zero cannot be a starter in a composition pair.
    size = 1
    while size < 2 * len(source['compositions']):
        size *= 2
    slots = [(0, 0, 0)] * size
    for row in source['compositions']:
        a, b, merged = (int(row[i:i + 6], 16) for i in (0, 6, 12))
        assert 0 < a <= 0x10ffff
        slot = (a * 31 + b) % size
        while slots[slot][0] != 0:
            slot = (slot + 1) % size
        slots[slot] = a, b, merged
    yield 'composition_slots', 32, [cp for slot in slots for cp in slot]


def wide_literal(values, width):
    # Wide strings keep one code unit per entry on both little- and big-endian targets.
    # Reject surrogates or a future index that no longer fits the chosen width.
    limit = 0xffff if width == 16 else 0x10ffff
    if any(not 0 <= v <= limit or 0xd800 <= v <= 0xdfff for v in values):
        raise ValueError("Unicode index no longer fits one code unit")
    prefix = 'u' if width == 16 else 'U'
    return prefix + '"' + ''.join(f'\\u{v:04x}' if v <= 0xffff else f'\\U{v:08x}' for v in values) + '"'


if __name__ == '__main__':
    target = Path(__file__).resolve().parents[2] / 'src/stdlib/text/unicode/data.jvav'
    source = tables(sys.argv[1])
    generated = list(indexed_tables(source, sys.argv[1]))
    with target.open('w', encoding='utf-8') as out:
        print('// Generated by tools/unicode/generate.py from Unicode 17.0.0. See LICENSE.', file=out)
        print('namespace std.text.unicode.data', file=out)
        for name, records in source.items():
            print(name, len(records))
            print(f'\nfun {name}(): string_view = "{"".join(records)}"', file=out)
    # The original hexadecimal tables remain available by explicit import.
    # Users of normalize and graphemes only need the indexed representation.
    lookup = target.parents[2] / 'detail/unicode_index.jvav'
    with lookup.open('w', encoding='utf-8') as out:
        print('// Generated by tools/unicode/generate.py from Unicode 17.0.0. See ../text/unicode/LICENSE.', file=out)
        print('namespace std.detail.unicode_index', file=out)
        for name, width, units in generated:
            print(name, len(units))
            print(f'\nfun {name}(): string{width}_view = {wide_literal(units, width)}', file=out)
