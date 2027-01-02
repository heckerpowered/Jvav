"""Compile C header imports through an external Clang, then link a separate C object."""

import argparse
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile


def run(*command, error=None, env=None):
    result = subprocess.run(command, cwd=root, capture_output=True, text=True, timeout=60, env=env)
    if error is None:
        assert result.returncode == 0, result
    else:
        assert result.returncode != 0 and error in result.stderr, result
    return result.stdout


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("compiler", type=Path)
compiler = parser.parse_args().compiler.resolve()
cc = shutil.which("cc") or shutil.which("clang")
with tempfile.TemporaryDirectory() as directory:
    root = Path(directory)
    (root / "src").mkdir()
    (root / "include path").mkdir()
    (root / "include path/scale.h").write_text("""
#ifndef FACTOR
#error missing FACTOR
#endif
#define SCALE 7
enum { FIRST = 3, SECOND };
typedef unsigned short word;
typedef const char Letter;
typedef struct { int x; int y; } Point;
Point scale(Point p, word factor);
int matches(Letter *text);
float twice(float x);
int unsupported(float _Complex x);
""")
    (root / "src/local.h").write_text('#include "scale.h"\n')
    (root / "src/lib.c").write_text("""
#include "local.h"
#include <string.h>
Point scale(Point p, word factor) {
    return (Point){p.x * factor, p.y * factor};
}
int matches(Letter *text) { return !strcmp(text, "hello"); }
float twice(float x) { return 2.0f * x; }
""")
    (root / "src/main.jvav").write_text(r'''
import C "./local.h"
import C "stdio.h"
import C "./local.h"

fun main(): int {
    val factor: word = SCALE
    val p = scale(Point(FACTOR, SECOND), factor)
    unsafe {
        if (matches(c"hello") != 1) return 1
        val doubled: float = twice(1.25f)
        if (doubled != 2.5f) return 2
        discard printf(c"%d,%d\n", p.x, p.y)
    }
    return 0
}
''')
    flags = ["-I", "include path", "-DFACTOR=6"]
    run(compiler, *flags, "-O2", "-c", "src/main.jvav", "-o", "main.o")
    run(cc, *flags, "src/lib.c", "main.o", "-o", "local.exe")
    assert run(root / "local.exe").strip() == "42,28"

    # C permits a struct tag and a function to share a name. The prototype
    # can even precede the typedef that provides the Jvav value type.
    (root / "tags.h").write_text("""
struct counter;
typedef struct counter *counter_ptr;
int counter(counter_ptr out);
typedef struct counter counter_data;
struct counter { int value; };
struct sample { int count; };
typedef struct sample *sample_ptr;
int sample(sample_ptr out);
typedef int struct_sample;
struct local_only { int value; };
static inline int local_only(void) { return 0; }
""")
    (root / "tags.c").write_text("""
#include "tags.h"
int counter(counter_ptr out) { out->value = 40; return 0; }
int sample(struct sample *out) { out->count = 2; return 0; }
""")
    (root / "tags.jvav").write_text("""
import C "./tags.h"
fun main(): int {
    var a = counter_data(0)
    var b = struct_sample_(0)
    val total: struct_sample = 42
    val expected = local_only(total)
    unsafe {
        val p: counter_ptr = &a
        if (counter(p) != 0 || sample(&b) != 0) return 1
    }
    return a.value + b.count - expected.value
}
""")
    run(compiler, "-c", "tags.jvav", "-o", "tags.o")
    run(cc, "tags.c", "tags.o", "-o", "tags.exe")
    run(root / "tags.exe")

    (root / "print.jvav").write_text(r'''
import C "stdio.h"
import C "string.h"
fun main(): int {
    val small: uint8 = 7
    val n: uint32 = 42
    if (strcmp(c"Hello", c"Hello") != 0) return 1
    discard puts(c"Hello")
    discard C.printf(c"%s %d %04u %.1f %zu %%\n", c"ok", small, n, 1.5, strlen(c"abc"))
    return 0
}
''')
    run(compiler, "-O2", "-c", "print.jvav", "-o", "print.o")
    run(cc, "print.o", "-o", "print.exe")
    assert run(root / "print.exe").splitlines() == ["Hello", "ok 7 0042 1.5 3 %"]

    def rejected(text, error="unsafe"):
        (root / "unchecked.jvav").write_text(text + "\n")
        run(compiler, "--locale", "en", "unchecked.jvav", error=error)

    stdio = 'import C "stdio.h"\n'
    for expression in ['printf(c"%u", 1)', 'printf(c"%d")', 'printf(c"%%", 1)', 'printf(c"%d", 1.5)']:
        rejected(stdio + 'fun test(): int = ' + expression, "do not match")
    rejected(stdio + 'fun test(fmt: view char*): int = printf(fmt, 42)')
    rejected(stdio + 'fun test(p: view char*): int = printf(c"%s", p)')
    rejected(stdio + 'fun test(p: int*): int = printf(c"%n", p)')
    rejected(stdio + 'fun test(p: view char*): int = puts(p)')
    rejected('import C "./tags.h"\nfun test(): int { var a = counter_data(0); return counter(&a) }')
    (root / "local_stdio.h").write_text("int printf(const char *, ...);\n")
    rejected('import C "./local_stdio.h"\nfun test(): int = printf(c"%d", 42)')
    rejected(stdio + 'import C "./local_stdio.h"\nfun test(): int = printf(c"%d", 42)')
    rejected('extern "C" fun puts(x: view char*): int\nfun test(): int = puts(c"abc")')

    # The prefix includes calls, arguments and postfix access. It cannot
    # extend across a binary operator, an argument separator or a statement.
    api = """extern "C" fun read_x(p: view int*): int
extern "C" fun load_text(p: view char*): int
fun plus(a: int, b: int): int = a + b
fun call(f: () -> int): int = f()
"""
    (root / "prefix.jvav").write_text(api + """
fun read(p: view int*): int = unsafe p.read_x()
fun sum(p: view int*): int = unsafe (read_x(p) + read_x(p))
fun nested(p: view int*): int = unsafe plus(read_x(p), read_x(p))
fun trailing(): int = unsafe call { -> unsafe load_text(c"text") }
fun explicit(): int = unsafe call({ -> unsafe load_text(c"text") })
fun statement(p: view int*) {
    unsafe read_x(p)
    val n = unsafe read_x(p)
    unsafe { discard unsafe read_x(p); discard read_x(p) }
    discard n
}
unsafe noexcept fun naked(): int = 1
unsafe naked()
unsafe noexcept(naked())
unsafe unsafe naked()
""")
    run(compiler, "--locale", "en", "prefix.jvav")
    for expression in ("unsafe read_x(p) + read_x(p)", "plus(unsafe read_x(p), read_x(p))"):
        rejected(api + "fun demo(p: view int*): int = " + expression, "explicit unsafe")
    rejected(api + "fun demo(p: view int*) { unsafe read_x(p); read_x(p) }", "explicit unsafe")
    # Both forms of a closure start a fresh safety context.
    rejected(api + 'fun demo(): int = unsafe call { -> load_text(c"text") }', "explicit unsafe")
    rejected(api + 'fun demo(): int = unsafe call({ -> load_text(c"text") })', "explicit unsafe")
    rejected("fun demo(p: view int*) { unsafe (*p = 2) }", "read-only")
    rejected("fun demo() { val a = {1, 2}; discard unsafe a[9] }", "array index 9")
    rejected("fun demo() { discard unsafe }", "expected an expression")

    if platform.system() == "Darwin":
        (root / "mach.jvav").write_text(r'''
import C "mach/mach_time.h"
import C "stdio.h"
fun main(): int {
    var info = mach_timebase_info_data_t(0, 0)
    if (mach_timebase_info(&info) != 0) return 1
    discard printf(c"%u %u\n", info.numer, info.denom)
    return 0
}
''')
        run(compiler, "-g", "-c", "-O0", "mach.jvav", "-o", "mach.o")
        run(cc, "mach.o", "-o", "mach")
        numer, denom = map(int, run(root / "mach").split())
        assert numer > 0 and denom > 0
        mach = 'import C "mach/mach_time.h"\n'
        rejected(mach + 'fun test(p: mach_timebase_info_t): int = mach_timebase_info(p)')
        rejected(mach + 'fun test(): int = mach_timebase_info(null)')

        (root / "sdk.jvav").write_text(r'''
import C "unistd.h"
import C "stdio.h"
import C "string.h"
import C "sys/time.h"
fun main(): int {
    val process: pid_t = getpid()
    var t = timeval(0, 0)
    if (gettimeofday(&t, null) != 0) return 1
    val count: size_t = strlen(c"Jvav")
    discard printf(c"%d %d %zu\n", process, STDOUT_FILENO, count)
    return 0
}
''')
        run(compiler, "-c", "sdk.jvav", "-o", "sdk.o")
        run(cc, "sdk.o", "-o", "sdk")
        pid, stdout, size = map(int, run(root / "sdk").split())
        assert pid > 0 and stdout == 1 and size == 4

        (root / "io.jvav").write_text(r'''
import C "unistd.h"
import C "time.h"
fun main(): int {
    var seconds: time_t = 0
    if (time(&seconds) <= 0 || time(null) <= 0) return 1
    var timestamp = timespec(0, 0)
    if (clock_getres(CLOCK_MONOTONIC, &timestamp) != 0) return 4
    if (clock_gettime(CLOCK_MONOTONIC, &timestamp) != 0) return 5
    var bytes: uint8[4] = {0, 74, 86, 0}
    if (write(1, &bytes[1], 2) != 2) return 2
    if (read(-1, &bytes[0], 4) >= 0) return 3
    return 0
}
''')
        run(compiler, "-c", "io.jvav", "-o", "io.o")
        run(cc, "io.o", "-o", "io")
        assert run(root / "io") == "JV"
        io = 'import C "unistd.h"\nfun test() { var bytes: uint8[4] = {}; discard '
        rejected(io + 'write(1, &bytes[1], 4) }')
        rejected(io + 'read(0, &bytes[0], 5) }')
        rejected('import C "time.h"\nfun test(): int = clock_gettime(CLOCK_MONOTONIC, null)')

    (root / "bad.jvav").write_text('import C "does_not_exist_345.h"\n')
    run(compiler, "--locale", "en", "bad.jvav", error="does_not_exist_345.h")
    (root / "bad.jvav").write_text('import C "scale.h"\nfun main(): int { return unsupported(0) }\n')
    run(compiler, "--locale", "en", *flags, "bad.jvav", error="undeclared function 'unsupported'")
    missing = dict(os.environ, MAMBA_CLANG=str(root / "missing-driver"))
    run(compiler, "--locale", "en", *flags, "src/main.jvav", env=missing, error="MAMBA_CLANG")
    (root / "plain.jvav").write_text('// import C "unused.h"\nfun main(): int { return 0 }\n')
    run(compiler, "plain.jvav", env=missing)
