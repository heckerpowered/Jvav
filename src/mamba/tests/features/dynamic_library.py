"""Native symbol leases hold a library open through their last use."""

import sys


def verify(run, reject):
    if sys.platform == "darwin":
        library, symbol = "/usr/lib/libSystem.B.dylib", "getpid"
    elif sys.platform == "win32":
        library, symbol = "kernel32.dll", "GetCurrentProcessId"
    elif sys.platform == "linux":
        from ctypes.util import find_library
        library, symbol = find_library("c"), "getpid"
        if not library:
            return
    else:
        return

    run(r"""
import std.system.dynamic_library
fun held(library: mut dynamic_library): int {
    val symbol = library.symbol("SYMBOL_NAME")
    val alias = symbol
    unsafe { if (alias.address() == null) return 1 }
    try { library.close(); return 2 } catch (library_error.in_use) {}
    unsafe { if (symbol.address() != alias.address()) return 3 }
    return 0
}
fun main(): int {
    val library = dynamic_library.open("LIBRARY_NAME")
    val result = held(library)
    if (result != 0 || !library.is_open()) return 4
    try { discard library.symbol(""); return 5 } catch (library_error.invalid_name) {}
    try { discard library.symbol("SYMBOL_NAME\0suffix"); return 6 } catch (library_error.invalid_name) {}
    try { discard library.symbol("jvav_missing_symbol_for_test"); return 7 } catch (library_error.symbol_not_found) {}
    library.close()
    library.close()
    if (library.is_open()) return 8
    try { discard library.symbol("SYMBOL_NAME"); return 9 } catch (library_error.closed) {}
    return 0
}
""".replace("SYMBOL_NAME", symbol).replace("LIBRARY_NAME", library))
