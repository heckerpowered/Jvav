"""Static type queries, descriptor visibility and reflected access."""


def verify(run, reject):
    run("""
struct Point(val x: int, var y: int = 4)
fun sum<T>(obj: view T): int {
    var n = 0
    for constexpr (field in typeof(T).fields) {
        if constexpr (!field.is_static) {
            n += field.get(obj)
        }
    }
    return n
}
fun main(): int {
    var p = Point(2)
    constexpr val t = typeof(p)
    if (t.size != 8 || t.name != "Point") return 1
    if (sum(p) != 6) return 2
    for constexpr (f in t.fields) {
        if constexpr (f.is_mutable) f.set(p, 12)
    }
    return p.y - 12
}
""")
    run("""
class Base(val x: int) {
    virtual fun score(n: int = 1): int = x + n
    private fun secret(): int = 42
}
class Child(x: int) : Base(x) {
    override fun score(n: int): int = x * n
    fun other(): int = 1
}
fun compute(a: Base): int {
    for constexpr (m in typeof(a).methods) {
        if constexpr (m.name == "score" && m.is_virtual) {
            for constexpr (param in m.parameters) {
                if constexpr (param.name == "n" && param.has_default && param.type == typeof(int)) {
                    return m.invoke(a, 4)
                }
            }
        }
    }
    return 0
}
fun main(): int {
    for constexpr (c in typeof(Child).constructors) {
        val a = c.invoke(5)
        if (compute(a) != 20) return 1
        if (typeof(a).methods.length != 2) return 2
        if (typeof(a).base.all_methods.length != 2) return 3
        for constexpr (m in typeof(a).all_methods) {
            if constexpr (m.visibility == "private") {
                unsafe { return m.invoke(a) - 42 }
            }
        }
    }
    return 4
}
""")
    run("""
struct Box<T>(val element: T)
class Base(val x: int)
class Sub(val y: int) : Base(4)
class Trace(var count: int) { fun bump(): int { this.count += 1; return count } }
fun describe<T...>(args: T...): int {
    var n = 0
    for constexpr (t in T) {
        if constexpr (typeof(t) == typeof(int)) n += 1
        if constexpr (typeof(t).name == "bool") n += 10
    }
    return n
}
fun main(): int {
    val b: Base = Sub(6)
    if (typeof(b).name != "Base") return 1
    val t = Trace(0)
    if (typeof(t.bump()).size != 4 || t.count != 0) return 2
    if (describe(1, false, 3) != 12) return 3
    for constexpr (t in typeof(Box<int>).template_arguments) {
        if (t.name != "int") return 4
    }
    return 0
}
""")
    run("""
class Secret(private var n: int, val m: int)
fun main(): int {
    val s = Secret(3, 4)
    if (typeof(s).fields.length != 1) return 1
    for constexpr (field in typeof(s).all_fields) {
        if constexpr (field.name == "n") {
            unsafe {
                field.set(s, field.get(s) + 7)
                return field.get(s) - 10
            }
        }
    }
    return 3
}
""")
    run("""
struct Box<T>(var item: T) { fun get(): T = item }
struct Tag { val value: int }
fun main(): int {
    var n = 0
    for constexpr (c in typeof(Box<int>).constructors) {
        val b = c.invoke(3)
        for constexpr (m in typeof(Box<int>).methods) {
            if constexpr (m.name == "get") n += m.invoke(b)
        }
    }
    for constexpr (c in typeof(Tag).constructors) {
        val t = c.invoke(4)
        n += t.value
    }
    return n - 7
}
""")
    run("""
class Node(val x: int, val y: int = 7)
fun compute(i: int, j: int = 2): int = i * j
fun main(): int {
    var n = 0
    constexpr val fields = typeof(Node).fields
    for constexpr (f in fields) {
        val x = Node(2)
        n += compute(i: f.get(x))
    }
    for constexpr (i in 0..<3) {
        n += compute(i: i)
    }
    return n - 24
}
""")
    run("""
import std.io
struct Row(val count: int, val valid: bool, val name: string)
fun print_fields<T>(obj: view T) {
    for constexpr (field in typeof(T).fields) {
        if constexpr (!field.is_static) {
            println(field.name, " = ", field.get(obj))
        }
    }
}
fun main(): int {
    print_fields(Row(3, true, "ok"))
    return 0
}
""", output="count = 3\nvalid = true\nname = ok\n")
    run("""
class A(val x: int, private val hidden: int)
class B(val y: int): A(1, 2)
fun main(): int {
    val b = B(3)
    var result = 0
    for constexpr (f in typeof(b).fields) {
        result = result * 10 + f.get(b)
        if constexpr (f.name == "x" && f.declaring_type != typeof(A)) wrong()
    }
    return result - 13
}
""")
    reject("""
class Secret(private var n: int, val m: int)
fun main(): int {
    val s = Secret(3, 4)
    if (typeof(s).fields.length != 1) return 1
    for constexpr (field in typeof(s).all_fields) {
        if constexpr (field.name == "n") {
            {
                field.set(s, field.get(s) + 7)
                return field.get(s) - 10
            }
        }
    }
    return 3
}
""", "is private")
    reject("""
class Secret(private var n: int, val m: int)
fun main(): int {
    val s = Secret(3, 4)
    if (typeof(s).fields.length != 1) return 1
    for constexpr (field in typeof(s).all_fields) {
        if constexpr (field.name == "m") {
            unsafe {
                field.set(s, field.get(s) + 7)
                return field.get(s) - 10
            }
        }
    }
    return 3
}
""", "read-only")
    reject("""
class Secret(private var n: int, val m: int)
fun check(s: view Secret): int {
    if (typeof(s).fields.length != 1) return 1
    for constexpr (field in typeof(s).all_fields) {
        if constexpr (field.name == "n") {
            unsafe {
                field.set(s, field.get(s) + 7)
                return field.get(s) - 10
            }
        }
    }
    return 3
}
""", "read-only")
    reject("""
struct X(val n: int)
fun main(): int {
    val t = typeof(X)
    return 0
}
""", "only be used at compile time")
    reject("""
fun leak() = typeof(int)
fun main(): int = 0
""", "only be used at compile time")
    run("""
struct Config {
    val n: int = 40
    private val delta = 2
    fun total(): int = n + delta
}
struct Secret {
    private val code: int
    fun read(): int = code
}
fun main(): int {
    if (typeof(Secret).constructors.length != 0) return 1
    for constexpr (c in typeof(Config).constructors) {
        if (c.invoke(n: 3).total() != 5) return 2
        unsafe {
            if (c.invoke(delta: 5, n: 3).total() != 8) return 3
        }
    }
    for constexpr (c in typeof(Secret).all_constructors) {
        unsafe { return c.invoke(42).read() }
    }
    return 4
}
""", status=42)
    reject("""
struct Secret { private val code: int }
fun main(): int {
    for constexpr (c in typeof(Secret).all_constructors) {
        val secret = c.invoke(code: 42)
    }
    return 0
}
""", "is private")
    run("""
struct Amount(val n: int) {
    Amount(x: double) : this(x as int) {}
    fun add(x: int): int = n + x
    fun add(s: string): int = n
    static fun make(n: double): int = n as int
    static fun make(n: int): int = n
}
fun main(): int {
    if (typeof(Amount).constructors.length != 2 || typeof(Amount).methods.length != 4) return 1
    var total = 0
    for constexpr (m in typeof(Amount).methods) {
        for constexpr (p in m.parameters) {
            if constexpr (m.is_static && p.type == typeof(double)) total += m.invoke(20.0)
            if constexpr (m.name == "add" && p.type == typeof(int)) total += m.invoke(Amount(21), x: 1)
        }
    }
    return total
}
""", status=42)
    run("""
class Parent<T>(val n: T) {
    fun add<U>(tag: U, extra: T = 2): T = n + extra
    static fun echo<U>(x: U): U = x
}
class Child(n: int) : Parent<int>(n)
fun main(): int {
    val p = Child(38)
    var result = 0
    for constexpr (m in typeof(Child).methods) {
        if constexpr (m.name == "add") {
            if constexpr (m.return_type == typeof(int) && m.declaring_type == typeof(Parent<int>)) {
                for constexpr (arg in m.parameters) {
                    if constexpr (arg.has_default) {
                        if constexpr (arg.type == typeof(int)) result += m.invoke(p, tag: false)
                    }
                }
            }
        }
        if constexpr (m.is_static) result += m.invoke<int>(2)
    }
    return result
}
""", status=42)
    run("""
interface Source<T> {
    fun read(): T
    fun plus<U>(amount: U, base: T = read()): T = base + (amount as T)
}
class Item() : Source<int> { override fun read(): int = 40 }
fun main(): int {
    val x: Source<int> = Item()
    var n = 0
    for constexpr (m in typeof(x).methods) {
        if constexpr (m.name == "plus" && !m.is_virtual && m.declaring_type == typeof(Source<int>)) {
            n += m.invoke(x, amount: 2.0)
        }
    }
    for constexpr (m in typeof(Item).methods) {
        if constexpr (m.name == "plus") n += m.invoke(Item(), base: 5, amount: 2.0)
    }
    return n - 7
}
""", status=42)
    run("""
struct Item(var n: int) { fun value(): mut ref int { return ref n } }
fun main(): int {
    var item = Item(2)
    for constexpr (m in typeof(Item).methods) {
        if constexpr (m.name == "value") {
            mut ref dest = m.invoke(item)
            dest += 40
        }
    }
    return item.n
}
""", status=42)
    reject("""
struct Box(val x: int) { fun echo<U>(v: U): U = v }
fun main(): int {
    for constexpr (m in typeof(Box).methods) return m.return_type.size as int
    return 0
}
""", "invalid reflection property")
    reject("""
struct Box(val x: int) { fun echo<U>(v: U): U = v }
fun main(): int {
    for constexpr (m in typeof(Box).methods) return m.invoke(2, 4)
    return 0
}
""", "invalid reflection property")
    run("""
interface Constant<val N: int> { fun plus<val M: int>(): int = N + M }
interface Offset<val N: int> : Constant<N> { fun plus<U>(v: U): int = N + (v as int) }
class Two() : Offset<2> {}
fun main(): int {
    val x: Offset<2> = Two()
    var n = 0
    for constexpr (m in typeof(Two).methods) {
        if constexpr (m.parameters.length == 0) n += m.invoke<18>(x)
        else n += m.invoke(x, v: 20.0)
    }
    return n
}
""", status=42)
    run("""
interface Index<T> {
    fun value<U>(x: U): int = 40
    fun value<U>(x: U, n: T): int = n as int
}
class Item() : Index<int> {}
fun main(): int {
    val item = Item()
    var total = 0
    for constexpr (m in typeof(Item).methods) {
        if constexpr (m.parameters.length == 1) total += m.invoke(item, true)
        else total += m.invoke(item, n: 2, x: false)
    }
    return total
}
""", status=42)
