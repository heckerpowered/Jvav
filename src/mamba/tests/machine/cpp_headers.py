"""Exercise external Clang++ bindings, ownership and exception cleanup."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile


def run(*args, error=None, env=None):
    result = subprocess.run(args, cwd=root, capture_output=True, text=True, timeout=90, env=env)
    if error is None:
        assert result.returncode == 0, result
    else:
        assert result.returncode != 0 and error in result.stderr, result
    return result.stdout


def compile_source(text, *flags, error=None, env=None):
    (root / "main.jvav").write_text(text, encoding="utf-8")
    return run(compiler, "--locale", "en", "main.jvav", *flags, error=error, env=env)


compiler = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="jvav cpp ") as folder:
    root = Path(folder)
    exe = root / "program.exe"
    program = r'''
import cpp <vector>
import cpp <iostream>

fun main(): int {
    try {
        val xs: vector<int> = vector<int>()
        xs.push_back(42)
        xs.push_back(1 << 3)
        val bytes = vector<byte>()
        bytes.push_back(128 as byte)
        bytes.push_back(255 as byte)
        if (bytes.at(0) != 128 || bytes.at(1) != 255) return 2
        cout << "value=" << xs[0] << ',' << xs.at(1) << '\n'
        return 0
    } catch { return 1 }
}
'''
    compile_source(program)
    compile_source(program, "-O0", "-g", "-o", exe)
    assert run(exe) == "value=42,8\n"

    compile_source(r'''
import cpp <vector>
import cpp <deque>
import cpp <list>
import cpp <iostream>

fun main(): int {
    try {
        val nums = vector<int>(2, 4)
        val alias = nums
        nums.reserve(128)
        alias.resize(3)
        nums.push_back(2)
        if (nums.size() != 4 || nums.capacity() < 128) return 2
        if (nums.front() + nums.back() != 6 || nums[1] != 4) return 3
        val ds = vector<double>(1)
        ds.push_back(1.25)
        val copy = ds.at(1)
        ds.clear()
        if (!ds.empty() || copy != 1.25) return 4
        val dq = deque<int>()
        dq.push_back(3)
        dq.push_front(9)
        val ls = list<int>()
        ls.push_back(dq.front())
        if (ls.front() != 9 || dq[1] != 3) return 5
        try { discard ds.at(17) } catch (cpp_error.out_of_range) {
            try { ds.pop_back() } catch (cpp_error.out_of_range) {
                val stream = cout << "测试 " << nums.size()
                stream << ' ' << copy << ' ' << true << endl
                return 0
            }
        }
        return 6
    } catch { return 7 }
}
''', "-O2", "-o", exe)
    assert run(exe) == "测试 4 1.25 1\n"

    compile_source(r'''
import cpp <vector>
using Number = int

fun first<T>(value: T): T {
    val v = vector<T>()
    v.push_back(value)
    return v[0]
}

fun outside(v: vector<Number>): int = v[4]

fun main(): int {
    try {
        if (first(42) != 42 || first(1.5) != 1.5) return 1
        return outside(vector<Number>())
    } catch (cpp_error.out_of_range) { return 0 }
    catch { return 2 }
}
''', "-O2", "-o", exe)
    assert run(exe) == ""

    include = root / "extra headers"
    include.mkdir()
    (include / "answer.hpp").write_text("inline int answer() { return 42; }\n")
    compile_source("""
import cpp <answer.hpp>
fun main(): int {
    try { return unsafe answer() - 42 }
    catch { return 1 }
}
""", "-I", include.name, "-o", exe)
    assert run(exe) == ""

    (root / "cleanup.hpp").write_text("struct Risky { ~Risky() noexcept(false) {} };\n")
    compile_source('import cpp "./cleanup.hpp"\nfun read() { unsafe { val item = Risky() } }',
                   error="nonthrowing destructor")

    (root / "services.hpp").write_text(r"""
namespace one {
inline int add(int a, int b) { return a+b; }
struct Counter { int n; Counter(int a): n(a) {} int value() const { return n; } };
}
namespace two {
inline int add(int a, int b) { return a+b+10; }
struct Counter { int n; Counter(int a): n(a) {} int value() const { return 2*n; } };
}
""")
    compile_source(r"""
import cpp "./services.hpp"
fun main(): int {
    try {
        unsafe {
            val a = cpp.one.Counter(cpp.one.add(1, 2))
            val b = cpp.two.Counter(cpp.two.add(1, 2))
            return a.value() + b.value() - 29
        }
    } catch { return 1 }
}
""", "-o", exe)
    assert run(exe) == ""
    compile_source('import cpp "./services.hpp"\nfun read(): int { unsafe { return add(1, 2) } }',
                   error="cpp.one.add")

    (root / "text.hpp").write_text(r"""
#include <string>
inline std::string greet(const std::string& whom) { return "Hi " + whom; }
inline std::string invalid_utf8() { return std::string(1, static_cast<char>(255)); }
template<class T> T duplicate(T value) { return value + value; }
""")
    compile_source(r"""
import cpp "./text.hpp"
import cpp <map>
import cpp <vector>
import cpp <iostream>
fun main(): int {
    try {
        val names = vector<string>(1, "first")
        names[0] = "中文"
        val copy = names[0]
        names.clear()
        try { names[0] = "" } catch (cpp_error.out_of_range) {
            unsafe {
                val scores = map<string, int>()
                scores["Alice"] = 100
                scores[copy] = scores["Alice"] - 1
                scores[""] = 10
                scores["a\0b"] = 11
                if (scores.at("") != 10 || scores["a\0b"] != 11 || scores.contains("a")) return 2
                val labels = map<int, string>()
                val counts = map<int, int>()
                counts[1] = 1
                labels[counts[1]] = greet(copy)
                val saved = labels[1]
                labels[1] = duplicate("你好")
                cout << saved << ' ' << scores["中文"] << ' ' << labels[1] << endl
                try { discard invalid_utf8() } catch (cpp_error.other) { return 0 }
            }
        }
        return 3
    } catch { return 1 }
}
""", "-O2", "-o", exe)
    assert run(exe) == "Hi 中文 99 你好你好\n"

    # Unused declarations, object-valued APIs and non-type templates in
    # these headers must not prevent importing the file or using a sibling.
    compile_source(r"""
import cpp <algorithm>
import cpp <cmath>
import cpp <numeric>
import cpp <filesystem>
import cpp <ranges>
import cpp <map>
import cpp <set>
import cpp <optional>
import cpp <iostream>
fun main(): int {
    try {
        unsafe {
            val first = optional<int>(max(41, 42))
            if (max(sqrt(4.0), 3.25) != 3.25) return 3
            val answer = optional<int>(gcd(84, first.value()))
            val scale = optional<double>(sqrt(81.0))
            val scores = map<int, int>()
            scores.insert_or_assign(7, clamp(answer.value(), 0, 50))
            val unique = set<int>()
            unique.insert(scores[7])
            answer.reset()
            if (!unique.contains(42) || answer.has_value()) return 2
            cout << scores.at(7) << ' ' << scale.value() << ' ' << answer.value_or(3) << endl
            return 0
        }
    } catch { return 1 }
}
""", "-O2", "-o", exe)
    assert run(exe) == "42 9 3\n"

    (include / "custom").write_text(r"""
#pragma once
#include <string>
namespace sample {
template<class T> T duplicate(T value) { return value + value; }
template<class A, class B> struct Combine {
    A first;
    B second;
    Combine(A a, B b): first(a), second(b) {}
    B sum() const { return first + second; }
};
inline int inc(int x) { return x + 1; }
int inc(double);
std::string ignored();
}
""")
    compile_source(r"""
import cpp <custom>
fun main(): int {
    try {
        unsafe {
            val item = Combine<int, double>(inc(19), 1.0)
            if (duplicate(item.sum()) != 42.0) return 2
            return 0
        }
    } catch { return 1 }
}
""", "-I", include.name, "-o", exe)
    assert run(exe) == ""
    compile_source("""
import cpp <algorithm>
import cpp <numeric>
import cpp <optional>

fun guarded(n: int): int {
    if (n < 0) return 0
    return gcd(n, 42)
}

fun main(): int {
    try {
        val item = optional<int>(gcd(84, 42))
        if (!item.has_value() || guarded(84) != 42) return 1
        val bounded = clamp(item.value(), 0, 50)
        item.reset()
        return min(max(bounded, 7), 100) - item.value_or(42)
    } catch { return 2 }
}
""", "-O2", "-o", exe)
    assert run(exe) == ""
    compile_source("import cpp <numeric>\nfun demo(n: int): int = gcd(n, 4)", error="unsafe")
    compile_source("import cpp <algorithm>\nfun demo(n: int): int = clamp(1, 0, n)", error="unsafe")
    compile_source("import cpp <algorithm>\nfun demo(): int = clamp(1, 4, 2)", error="false")
    compile_source("import cpp <numeric>\nfun demo(n: int): int { unsafe { return gcd(n, 4) } }")
    compile_source("import cpp <numeric>\nfun demo(n: int): int = unsafe n.gcd(4)")
    compile_source("import cpp <algorithm>\nfun demo(): int = unsafe clamp(1, 4, 2)", error="false")
    (root / "local_math.hpp").write_text("inline int gcd(int, int) { return 42; }\n")
    compile_source('import cpp "./local_math.hpp"\nfun demo(): int = gcd(6, 4)', error="unsafe")
    compile_source('import cpp "./local_math.hpp"\nfun demo(): int = unsafe gcd(6, 4)')
    compile_source("import cpp <algorithm>\nfun demo() { unsafe { discard clamp(1, 2, 3.5) } }",
                   error="std::clamp")
    compile_source("import cpp <filesystem>\nfun demo() { unsafe { val path = current_path() } }",
                   error="cannot cross the C++ boundary")
    compile_source("import cpp <numeric>\nimport cpp <missing-project-header>", error="missing-project-header")
    (root / "metrics.hpp").write_text(r'''
#pragma once
#include <stdexcept>
namespace metrics {
inline int live = 0;
inline int destroyed = 0;
class Counter {
    int count;
public:
    explicit Counter(int n) : count(n) {
        if (n < 0) throw std::out_of_range("count");
        ++live;
    }
    ~Counter() noexcept { --live; ++destroyed; }
    void add(int n) { count += n; }
    void add(double n) { count += static_cast<int>(2*n); }
    int value() const { return count; }
};
template<typename T> struct Box {
    T element;
    explicit Box(T value) : element(value) {}
    void set(T v) { element = v; }
    T get() const { return element; }
};
inline int current() { return live; }
inline int drops() { return destroyed; }
inline int twice(int input) { return input*2; }
}
''')
    lifetime = r'''
import cpp "./metrics.hpp"

fun early(): int {
    unsafe {
        val first = Counter(40)
        val alias = first
        alias.add(1)
        alias.add(0.5)
        if (current() != 1) return 9
        return first.value()
    }
}

fun unwind() {
    unsafe {
        val c = Counter(1)
        val invalid = Counter(-2)
        discard invalid.value() + c.value()
    }
}

fun main(): int {
    try {
        unsafe {
            if (early() != 42 || current() != 0 || drops() != 1) return 2
            try { unwind() } catch (cpp_error.out_of_range) {
                if (current() != 0 || drops() != 2) return 3
                val box = Box<int>(1)
                box.set(twice(21))
                if (box.get() != 42) return 4
                return 0
            }
        }
        return 5
    } catch { return 6 }
}
'''
    for optimization in ("-O0", "-O2"):
        compile_source(lifetime, optimization, "-o", exe)
        assert run(exe) == ""

    compile_source(r'''
import cpp <vector>
import C "stdio.h"
fun main(): int { try { val v = vector<int>(); v.push_back(8); unsafe { discard printf(c"%d\n", v.at(0)) }; return 0 } catch { return 1 } }
''', "-o", exe)
    assert run(exe) == "8\n"

    for source, error in [
        ("val xs = vector<bool>()", "unsupported C++ template argument"),
        ("val xs = vector<string_view>()", "unsupported C++ template argument"),
        ("val xs = vector<int>(1, 2, 3)", "no supported C++ constructor"),
        ("val xs = vector<int>(); val p = xs._cpp_address", "has no member"),
        ('val xs = vector<int>(); xs.push_back("bad")', "expected int"),
    ]:
        compile_source("import cpp <vector>\nfun demo() { " + source + " }", error=error)
    compile_source('import cpp "./metrics.hpp"\nfun demo() { val c = Counter(1) }', error="unsafe")
    compile_source("import cpp <vector>\nnoexcept fun demo() { val v = vector<int>() }", error="noexcept")
    compile_source('import cpp "./missing.hpp"\n', error="missing.hpp")
    compile_source("import cpp <vector>\nimport std.collections\nfun demo() { val v = vector<int>() }",
                   error="ambiguous")
    compile_source("import cpp <vector>\nimport std.collections\nfun demo() { val v = cpp.vector<int>(); "
                   "val w = std.collections.vector<int>() }")
    missing = dict(os.environ, MAMBA_CLANGXX=str(root / "no-such-clang"))
    compile_source(program, error="MAMBA_CLANGXX", env=missing)
    compile_source("// import cpp <vector>\nfun main(): int = 1 << 2", env=missing)
