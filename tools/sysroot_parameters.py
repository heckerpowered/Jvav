"""Parameter labels shared by the native and Windows SDK projections."""
import re
from pathlib import Path

from clang.cindex import CursorKind, TypeKind

PARAMETER_NAME = re.compile(r"[a-zA-Z_]\w*", re.ASCII)


def read_labels(path: Path):
    labels = {}
    for number, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        function, *names = line.split()
        key = (function, len(names))
        if not names or any(not PARAMETER_NAME.fullmatch(name) for name in names):
            raise ValueError(f"{path}:{number}: invalid parameter label")
        if key in labels or len(set(names)) != len(names):
            raise ValueError(f"{path}:{number}: duplicate signature or parameter")
        labels[key] = names
    return labels


def parameter_names(parameters, reserved, labels=()):
    names = []
    used = set()
    for i, arg in enumerate(parameters):
        name = labels[i] if labels else arg.spelling.lstrip("_")
        if name in reserved and arg.spelling.startswith("_") and not arg.spelling.startswith("__"):
            name = arg.spelling
        if name in reserved:
            name += "_"
        if not PARAMETER_NAME.fullmatch(name):
            name = f"arg{i}"
        base = name
        suffix = 2
        while name in used:
            name = f"{base}_{suffix}"
            suffix += 1
        names.append(name)
        used.add(name)
    return names


def callback_parameters(original, cursor, types, reserved, labels, site):
    # Canonical function types erase names. Look at the declaration of the
    # pointer typedef, or the field/argument for an inline function pointer.
    alias = original.spelling.removesuffix(" *")
    while original.kind == TypeKind.TYPEDEF:
        cursor = original.get_declaration()
        original = cursor.underlying_typedef_type
    parameters = []
    if cursor:
        parameters = [child for child in cursor.get_children() if child.kind == CursorKind.PARM_DECL]

    # A label at the use site overrides the callback typedef's labels.
    arity = len(types)
    names = labels.get((site, arity)) or labels.get(("callback." + alias, arity))
    if not names:
        if len(parameters) != arity or not any(p.spelling for p in parameters):
            return ", ".join(types)
        names = parameter_names(parameters, reserved)
    return ", ".join(f"{name}: {typ}" for name, typ in zip(names, types))
