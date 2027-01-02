def verify(run, reject):
    run("""
interface Readable { fun read(): int }
abstract class Base(protected val x: int) : Readable {
    abstract override fun read(): int
    virtual fun twice(n: int = 2): int = x * n
    fun offset(): int = x
}
class Derived(n: int, val y: int = 1) : Base(n) {
    override fun read(): int = x + y
    final override fun twice(k: int): int = super.twice(k) + y
}
fun use(a: Base): int = a.read() + a.twice(n: 3)
fun main(): int {
    val d = Derived(4)
    val i: Readable = d
    if (i.read() != 5) return 1
    if (d.offset() != 4 || d.twice() != 9) return 2
    if (use(d) != 18) return 3
    return 0
}
""")
    run("""
interface Readable<out T> { fun read(): T }
class Box<T>(val x: T) : Readable<T> { override fun read(): T = x }
fun get(one: Readable<int>): int = one.read()
fun main(): int {
    val b = Box<int>(7)
    if (get(b) != 7) return 1
    return 0
}
""")
    run("""
struct Base(val n: int) { virtual fun number(): int = n }
struct Derived(n: int, val m: int) : Base(n) {
    override fun number(): int = super.number() + m
}
fun value(view obj: Base): int = obj.number()
fun main(): int {
    val x = Derived(3, 4)
    ref a: Base = x
    if (x.n != 3 || a.number() != 7) return 1
    if (value(x) != 7) return 2
    val b = Base(x)
    if (b.number() != 3) return 3
    return 0
}
""")
    run("""
var total = 0
class Base(val n: int) {
    virtual fun f(): int = n
    ~Base() { total = total * 10 + f() }
}
class Child(n: int) : Base(n) {
    override fun f(): int = super.f() + 1
    ~Child() { total = total * 10 + f() }
}
fun use(): int {
    val b: Base = Child(2)
    if (b !is Child) return 1
    val c = b as Child
    if (b.f() != 3 || c.n != 2) return 2
    return 0
}
fun main(): int {
    if (use() != 0) return 4
    if (total != 32) return 5
    return 0
}
""")
    run("""
interface A { fun a(): int = 3 }
interface B { fun a(): int = 4 }
interface C : A { fun plus(): int = a() + 1 }
struct One : C {}
class Two : A, B { override fun a(): int = super<A>.a() + super<B>.a() }
fun check(one: A): int = one.a()
fun main(): int {
    if (One().plus() != 4 || check(One()) != 3) return 1
    if (Two().a() != 7 || check(Two()) != 7) return 2
    return 0
}
""")
    run("""
class Animal(val n: int)
class Cat() : Animal(4)
interface Reader<out T> { fun read(): T }
class CatReader() : Reader<Cat> { override fun read(): Cat = Cat() }
class Container<T>(val x: T) {
    virtual fun get(): T = x
}
class Child(v: Cat) : Container<Cat>(v) {
    override fun get(): Cat = super.get()
}
fun handle(r: Reader<Animal>): int = r.read().n
fun main(): int {
    val r: Reader<Cat> = CatReader()
    val d: Container<Cat> = Child(Cat())
    if (d.get().n != 4 || handle(r) != 4 || handle(CatReader()) != 4) return 1
    return 0
}
""")
    run("""
class Food(val n: int)
class Meat() : Food(1)
class Veg() : Food(2)
class Animal {
    virtual fun eat(portion: Meat): int = portion.n
    virtual fun eat(greens: Veg): int = greens.n
    virtual fun create(): Food = Food(5)
}
class Dog() : Animal() {
    override fun eat(item: Food): int = 40 + item.n
    override fun create(): Meat = Meat()
}
fun main(): int {
    val d = Dog()
    val a: Animal = d
    if (a.eat(portion: Meat()) != 41 || a.eat(greens: Veg()) != 42) return 1
    if (d.eat(item: Food(3)) != 43 || a.create() !is Meat) return 2
    return 0
}
""")
    run("""
var log = 0
class A(val x: int) {
    virtual fun speak(): int = x
    init { log = log * 10 + speak() }
    ~A() { log = log * 10 + speak() }
}
class B : A {
    val y: int
    B(n: int) : super(n) { y = 2; log = log * 10 + speak() }
    override fun speak(): int = y
    ~B() { log = log * 10 + speak() }
}
fun check(): int { val b: A = B(1); return b.speak() }
fun main(): int {
    if (check() != 2) return 1
    if (log != 1221) return 2
    return 0
}
""")
    run("""
enum Fault { bad }
var log = 0
class Item(val n: int) { ~Item() { log = log * 10 + n } }
class Parent(val p: Item) {
    ~Parent() { log = log * 10 + 2 }
}
fun fail(): int { throw Fault.bad }
class Child() : Parent(Item(1)) {
    val first: Item = Item(3)
    val second: int = fail()
    ~Child() { log = log * 10 + 4 }
}
fun main(): int {
    val x = try? Child()
    if (x.has_value) return 1
    if (log != 321) return 2
    return 0
}
""")
    run("""
interface Change { fun bump(): int }
struct Value(var n: int) : Change { override fun bump(): int { n += 1; return n } }
fun next(x: mut Change): int = x.bump()
fun main(): int {
    var v = Value(1)
    if (next(v) != 2 || v.n != 2) return 1
    var obj: Change = v
    if (obj.bump() != 3 || v.n != 2) return 2
    return 0
}
""")
    reject("dynamic interface Reader { fun read(): int }")
    reject("class A : B() {} class B : A() {}", "inheritance cycle")
    reject("final class A {} class B : A() {}", "final type")
    reject("class A {} struct B : A() {}", "between class and struct")
    reject("struct A {} class B : A() {}", "between class and struct")
    reject("class A {} class B {} class C : A(), B {}", "one concrete base")
    reject("class A { fun f(): int = 1 } class B : A() { fun f(): int = 2 }", "hides")
    reject("class A { override fun f(): int = 1 }", "does not override")
    reject("class A { virtual fun f<T>(x: T): T = x }", "template parameters")
    reject("class A { virtual fun f(): int = 1 } class B : A() { fun f(): int = 2 }", "requires override")
    reject("abstract class A { abstract fun f(): int } class B : A() {}", "abstract method")
    reject("abstract class A {} fun make(): A = A()", "abstract type")
    reject("struct A(val x: int)\nstruct B(x: int) : A(x)\nfun bad(x: B): A = x")
    reject("interface I { fun f(): int } class C : I { fun f(): int = 1 }", "requires override")
    reject("interface A { fun f(): int = 1 } interface B { fun f(): int = 2 } class C : A, B {}", "ambiguous interface defaults")
    reject("""
class A { virtual fun f(): int = 1 }
class B : A() { final override fun f(): int = 2 }
class C : B() { override fun f(): int = 3 }
""", "final method")
    run("""
interface Reader<T> {
    fun read(): T
    fun read_as<U>(): U = read() as U
}
class Box<T>(val value: T) : Reader<T> {
    override fun read(): T = value
}
fun get(r: Reader<int>): double = r.read_as<double>()
fun main(): int = get(Box<int>(5)) as int
""", status=5)
    run("""
class Animal(val n: int)
class Cat() : Animal(4)
fun clone(item: Animal): Cat = Cat()
fun apply(call: (Cat) -> Animal): int = call(Cat()).n
fun main(): int = apply(clone)
""", status=4)
    run("""
class A(val n: int)
class B : A(3) { val y: int; val z = 4 }
struct X(val n: int)
struct Y : X(5) { val y: int }
fun main(): int {
    val x = B(4)
    val other = B(z: 7, y: 6)
    val y = Y(y: 6)
    return x.n + x.y + x.z + other.y + other.z + y.n + y.y
}
""", status=35)
    reject("class A(val n: int)\nclass B : A {}", "no base constructor")
    reject("class A(val n: int)\nclass B : A { B(x: int) : super(x) {} B() {} }", "no base constructor")
    reject("class A {} interface I { fun f(): int = 1 } class B : A, I() {}", "invalid super")
    reject("interface Bad<out T> { fun take(t: T) }", "invalid variance")
    reject("interface Bad<in T> { fun read(): T }", "invalid variance")
    reject("interface X<in T> { fun put(t: T) } interface Y<out T> : X<T> {}", "invalid variance")
    reject("""
abstract class Base {
    abstract fun read(): int
    fun forward(): int = read()
    init { val n = forward() }
}
""", "abstract method")
    reject("""
abstract class Base {
    abstract fun read(): int
    ~Base() { val n = forward(this) }
}
fun forward(b: Base): int = b.read()
""", "abstract method")
    reject("""
class Base {
    val n: int
    fun read(): int = n
    Base() { val a = forward(this); n = a }
}
fun forward(b: Base): int = b.read()
""", "before")
    run("""
class A {
    virtual fun f(n: int): int requires n >= 2 ensures result > 0 = n
}
class B : A() {
    override fun f(m: int): int requires m >= 1 = m
}
fun main(): int = B().f(1)
""", status=1)
    reject("""
class A { virtual fun f(n: int): int requires n >= 2 = n }
class B : A() { override fun f(m: int): int requires m >= 3 = m }
""","inherited contract")
    reject("""
class A { virtual fun f(): int ensures result > 0 = 1 }
class B : A() { override fun f(): int = -1 }
""","postcondition")
    reject("""
enum Failure { failed }
class A { virtual fun f(): int = 1 }
class B : A() { override fun f(): int { throw Failure.failed } }
""","inherited contract")
    reject("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    override fun get(): int = x + y
}
fun clone(ref a: object): object = a
fun copy(view b: Base): object = clone(ref b)
fun main(): int {
    val item = Derived(1,41)
    ref b: Base = item
    return b.y
}
""", "has no member")
    reject("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    override fun get(): int = x + y
}
fun reset(mut ref b: Base) { b = Base(9) }
fun main(): int {
    var d = Derived(20,22)
    reset(ref d)
    return d.get()
}
""", "direct binding requires")
    reject("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    override fun get(): int = x + y
}
fun main(): int {
    var d = Derived(20,22)
    mut ref b: Base = d
    b = Base(9)
    return d.get()
}
""", "direct binding requires")
    run("""
struct Base(var x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    override fun get(): int = x + y
}
fun inc(b: mut Base) { b.x++ }
fun main(): int {
    var d = Derived(19,22)
    inc(d)
    return d.get()
}
""", status=42)
    reject("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    override fun get(): int = x + y
}
fun reset(b: mut Base) { b = Base(9) }
fun main(): int {
    var d = Derived(20,22)
    reset(d)
    return d.get()
}
""", "direct binding requires")
    reject("""
struct Point(val n: int)
struct P3(n: int, val z: int) : Point(n)
fun run(view p: Point) { val copy: Point = p }
fun main() { val d = P3(20,22); run(d) }
""", "implicitly copy")
    run("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    override fun get(): int = x + y
}
fun reset(view b: Base) { val copy = Base((b)) }
fun main(): int {
    var d = Derived(20,22)
    reset(d)
    return d.get()
}
""", status=42)
    run("""
struct Base(val n: int)
struct Derived(n: int, val x: Base) : Base(n)
fun main(): int { val d = Derived(22,Base(42)); val c = d.x; return c.n }
""", status=42)
    reject("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    override fun get(): int = x + y
}
fun main(): int {
    val d = Derived(20,22)
    ref b: Base = d
    val same = b
    return same.get()
}
""", "implicitly copy")
    run("""
struct Base(val x: int) { virtual fun get(): int = x }
struct Derived(x: int, val y: int) : Base(x) {
    override fun get(): int = x + y
}
fun main(): int {
    val d = Derived(20,22)
    ref b: Base = d
    val same = Base(b)
    return same.get()
}
""", status=20)
    reject("""
struct Base(val n: int) { Base(view other: Base) = delete }
struct D(x: int): Base(x)
fun main(): int { val d = D(42); val b = Base(d); return b.n }
""", "cannot be copied")
    run("""
enum Fault { failed }
var count = 0
struct B(val n: int) {
    B(view old: B) {
        count += 1
        n = old.n
        if (n == 1) throw Fault.failed
    }
}
struct D(n: int, val y: int) : B(n)
fun copy(view x: D): B = B(x)
fun main(): int {
    val a = D(1,2)
    try { val b = copy(a); return 1 }
    catch (Fault.failed) {}
    val b = copy(D(40,1))
    return b.n + count
}
""", status=42)
    run("""
interface Sized<val N: int> { fun get(): int; fun count(): int = N }
struct Item(val n: int) : Sized<1> { override fun get(): int = n }
fun main(): int {
    val x: Sized<1> = Item(42)
    if (x is Sized<2>) return 1
    if ((x as? Sized<2>).has_value) return 2
    return x.get() + x.count() - 1
}
""", status=42)
    run("""
interface Reader<out T, val N: int> { fun read(): T }
class Animal(val n: int)
class Cat() : Animal(42)
class CatReader() : Reader<Cat, 7> { override fun read(): Cat = Cat() }
fun main(): int {
    val r: Reader<Animal, 7> = CatReader()
    if (r is Reader<Animal, 8>) return 1
    return r.read().n
}
""", status=42)
    reject("""
interface Sized<val N: int> { fun get(): int }
struct Item(val n: int) : Sized<1> { override fun get(): int = n }
fun bad(): Sized<2> = Item(42)
""", "Sized<2>")
    run("""
class Box(val n: int) { virtual fun read(): int = n }
class Der(x: int) : Box(x) { override fun read(): int = n + 1 }
class Child(x: int) : Der(x) { override fun read(): int = n + 2 }
fun replace(mut ref x: Box) { x = Child(40) }
fun main(): int {
    var x: Box = Box(1)
    replace(ref x)
    return x.read()
}
""", status=42)
    run("""
class Box(val n: int) { virtual fun read(): int = n }
class Der(x: int) : Box(x) { override fun read(): int = n + 1 }
class Child(x: int) : Der(x) { override fun read(): int = n + 2 }
fun choose(condition: bool): int {
    var x: Box = Der(41)
    if (condition) x = Child(40)
    return x.read()
}
fun main(): int {
    if (choose(false) != 42) return 1
    return choose(true)
}
""", status=42)
    run("""
class Box(val n: int) { virtual fun read(): int = n }
class Der(x: int) : Box(x) { override fun read(): int = n + 1 }
class Child(x: int) : Der(x) { override fun read(): int = n + 2 }
var outside: Box? = null
fun save(x: Box) { outside = x }
fun store() { val x = Child(40); save(x) }
fun main(): int {
    store()
    val y = Child(7)
    if (y.read() != 9) return 1
    return outside!!.read()
}
""", status=42)
    run("""
var count = 0
class Box(val n: int) {
    virtual fun read(): int = n
    ~Box() { count += n }
}
class Derived(n: int, val m: int) : Box(n) {
    override fun read(): int = m
}
fun main(): int {
    { val x: Box = Derived(42, 2); if (x.read() != 2) return 1 }
    return count
}
""", status=42)
    run("""
interface I { pure fun read(): int }
class B(val n: int) : I { override fun read(): int = n }
struct S(val n: int) : I { override fun read(): int = n }
pure fun call(b: I): int = b.read()
fun main(): int = call(B(20)) + call(S(22))
""", status=42)
    run("""
class B(val n: int) { virtual pure fun f(): int = n }
class C(x: int) : B(x) { override fun f(): int = super.f() + 1 }
pure fun read(x: B): int = x.f()
fun main(): int = read(C(41))
""", status=42)
    reject("""
interface I { pure fun read(): int }
class C(val n: int) : I { override fun read(): int = n }
var g = 0
class D() : C(0) { override fun read(): int = g }
""", "pure functions cannot read mutable global")
    reject("""
interface I { pure fun read(): int }
struct S(var n: int) : I { override fun read(): int { n += 1; return n } }
""", "pure functions cannot")
    reject("""
interface I { pure fun read(): int }
struct S(mut var n: int) : I { override fun read(): int { n += 1; return n } }
""", "pure functions cannot")
    run("""
var g = 0
class B { virtual fun add(): int = 42 }
class C : B() { override fun add(): int = super.add() }
class D : C() { override fun add(): int { g += 1; return g }
    pure fun call(): int = super.add()
}
fun main(): int = D().call()
""", status=42)
    reject("""
var g = 0
class B { virtual fun f(): int { g += 1; return g } }
class C : B() { override fun f(): int = 1
    pure fun test(): int = super.f() }
""", "pure functions cannot modify global")
    reject("""
var g = 0
class B { virtual fun f(): int = 1
    virtual fun add(): int = f() }
class C : B() { override fun f(): int { g += 1; return g }
    pure fun test(): int = super.add() }
""", "pure functions cannot modify global")
    run("""
interface I { fun read(): int = 42 }
var g = 0
class C : I { override fun read(): int { g += 1; return g }
    pure fun call(): int = super<I>.read() }
fun main(): int = C().call()
""", status=42)
    run("""
class B { virtual fun read(): int = 42 }
class C : B() { override fun read(): int { val x=C(); return 1 }
    noalloc fun test(): int = super.read() }
fun main(): int = C().test()
""", status=42)
    reject("""
class C { virtual fun read(): int = 42 }
class D : C() { override fun read(): int = super.read() }
class E : D() { override fun read(): int { val x=C(); return 1 } }
noalloc fun test(c:C): int = c.read()
""", "cannot prove noalloc")
    run("""
interface Source<T> {
    fun read(): T
    fun add<U>(value: U, extra: T = read()): T = (value as T) + extra
    fun twice<U>(value: U, other: U = value): U = value + other
    fun unwrap<U>(value: U?, extra: T = 2): T = (value!! as T) + extra
}
class Forty() : Source<int> { override fun read(): int = 40 }
fun main(): int {
    val x: Source<int> = Forty()
    val item: int? = 40
    if (x.add(value: 2) != 42) return 1
    if (x.add(extra: 6, value: 36.0) != 42) return 2
    if (x.twice(21) != 42) return 3
    if (x.unwrap(item) != 42) return 4
    return Forty().add<double>(2)
}
""", status=42)
    run("""
interface Add<T, val N: int> {
    fun plus<U>(v: U): T = (N + (v as int)) as T
    fun constant<val K: int>(): int = K + N
    fun total<A...>(values: A...): int {
        var n = N
        for constexpr (value in values) n += value as int
        return n
    }
}
class Number<val N: int>() : Add<int, N> {}
class Two() : Number<2>()
fun main(): int {
    val t = Two()
    val x: Add<int, 2> = t
    if (t.plus(40.0) != 42 || x.plus(40) != 42) return 1
    if (x.constant<38>() + x.constant<0>() != 42) return 2
    if (t.total() + t.total(38.0) != 42) return 3
    if (Number<5>().constant<37>() != 42) return 4
    return x.total(1, 39.0)
}
""", status=42)
    run("""
interface Add<T> { fun adjust<U>(x: U, amount: int = 2): T = ((x as int) + amount) as T }
interface Multiply<T> { fun adjust<U>(x: U, amount: double): T = ((x as double) * amount) as T }
interface Scale<T> : Add<T>, Multiply<T> {
    fun adjust<U>(x: U, a: int, b: int): T = (a + b) as T
}
class IntScale() : Scale<int> {}
fun main(): int {
    val scale: Scale<int> = IntScale()
    if (scale.adjust(40) != 42) return 1
    if (scale.adjust(amount: 4, x: 38.0) != 42) return 2
    if (scale.adjust<int>(amount: 2.0, x: 21) != 42) return 3
    return IntScale().adjust(false, b: 40, a: 2)
}
""", status=42)
    run("""
import std.type_traits
interface Kind<T> {
    fun classify<U>(v: U): int where is_same<U, T>() = 40
    fun classify<U>(v: U): int = 2
}
class A() : Kind<int> {}
fun main(): int {
    val a: Kind<int> = A()
    return a.classify(1) + a.classify(1.0)
}
""", status=42)
    reject("""
interface Codes { fun code<val N: int>(): int where N > 0 = N }
class A() : Codes {}
fun main(): int = A().code<0>()
""", "Unsatisfied requirement")
    reject("""
interface I {
    fun f<U>(x: U): int = 0
    fun f<V>(y: V): int = 1
}
fun main(): int = 0
""", "duplicate declaration")
    reject("""
interface Left { fun f<T>(x: T, y: int): int = 0 }
interface Right { fun f<T>(x: int, y: T): int = 1 }
class A() : Left, Right {}
fun main(): int = A().f(1, 1)
""", "ambiguous")
    run("""
import std.collections
fun main(): int {
    val numbers: int[3] = {1, -1, 20}
    val growable: int[] = {42, -42}
    var n = 0
    numbers.filter { it > 0 }.map { it * 2 }.for_each { n += it }
    growable.map { it as double }.map { it as int }.for_each { n += it }
    return n
}
""", status=42)
    run("""
class Base<T>() {
    fun convert<U>(value: U, extra: T = 2): T = (value as T) + extra
    protected fun echo<A>(a: A): A = a
}
class Middle<T>() : Base<T>()
class Child() : Middle<int>() {
    fun convert(): int = 1
    fun bonus(): int = super.convert(20.0) + echo(20)
}
fun main(): int {
    val child = Child()
    if (child.convert() != 1 || child.convert(value: 40.0) != 42) return 2
    if (child.convert<double>(extra: 2, value: 40) != 42) return 3
    return child.bonus()
}
""", status=42)
    run("""
struct Base<T>() {
    fun score<U>(v: U, delta: T = 1): T = (v as T) + delta
}
struct Child() : Base<int>() {
    fun score<U>(v: U): int = 40
}
fun main(): int {
    val child = Child()
    return child.score(false) + child.score(1.0, 1)
}
""", status=42)
    reject("""
class A<T>() { fun f<U>(value: U, extra: T): int = 1 }
class B() : A<int>() { fun f<V>(v: V, n: int): int = 2 }
fun main(): int = 0
""", "hides a non-virtual method")
    reject("""
class A() { private fun secret<T>(x: T): T = x }
class B() : A()
fun main(): int = B().secret(42)
""", "is private")
    run("""
interface First { fun f<T>(v: T): int = v as int }
interface Second { fun f<T>(v: T): int = 2 }
class C() : First, Second {
    fun sum(): int = super<First>.f<int>(40) + super<Second>.f(false)
}
fun main(): int = C().sum()
""", status=42)
    run("""
interface Kind {
    fun cost(value: double): int = 40
    fun cost<T>(value: T): int = 2
}
class A() : Kind {}
fun main(): int {
    val x: Kind = A()
    if (x.cost(1) != 40 || x.cost<bool>(true) != 2) return 1
    return A().cost(1) + A().cost<int>(1)
}
""", status=42)
    run("""
interface Kind<T> {
    fun choose<U, V>(x: U, y: V): T = 0
    fun choose<W, W>(x: W, y: W): T = 40
    fun choose<int, int>(x: int, y: int): T = 2
}
class A() : Kind<int> {}
fun main(): int {
    val x: Kind<int> = A()
    if (x.choose(1, true) != 0) return 1
    return x.choose(true, false) + A().choose(1, 2)
}
""", status=42)
    reject("""
interface I { fun f<U>(x: U): int = 1; fun f<int>(x: double): int = 2 }
class A() : I {}
fun main(): int = A().f(42)
""", "in the specialization")
    reject("""
interface I { fun f<U>(x: U): int = 1; fun f<int>(x: int): double = 2.0 }
class A() : I {}
fun main(): int = A().f(42)
""", "specialization returns")
    run("""
interface Addition {
    fun score<U>(value: U, amount: int): int = amount
}
class Base() { fun score<T>(v: T): int = 40 }
class Child() : Base(), Addition
fun main(): int {
    val child = Child()
    if (child.score(amount: 42, value: true) != 42) return 1
    return child.score(1) + child.score<bool>(false, 2)
}
""", status=42)
    run("""
interface First { fun read<T>(x: T): int = 40 }
class Adapter() : First {
    fun read(x: bool): int = 2
    fun read<U>(x: U, extra: int): int = extra
}
fun main(): int {
    val reader = Adapter()
    if (reader.read(true, 3) != 3) return 1
    return reader.read(true) + reader.read(1)
}
""", status=42)
    reject("""
class Base<T>() { fun echo(v: T): T = v }
class Child() : Base<int>()
fun main(): int = Child().echo<int>(42)
""", "not a function template")
    run("""
struct Scale() {
    fun f<T>(x: T): T = x
    fun f<T>(x: T, n: int): T = x * n
}
fun main(): int {
    val scale = Scale()
    if (scale.f(42) != 42 || scale.f<double>(1.5, 2) != 3.0) return 1
    return scale.f(n: 2, x: 21)
}
""", status=42)
    run("""
class Base<T>() {
    fun f<U>(x: U): int = 1
    fun f<U>(x: U, n: T): int = 2
    fun f<int>(x: int): int = x
    fun f<bool>(x: bool, n: T): int = n as int
}
class Child() : Base<int>()
fun main(): int {
    val c = Child()
    if (c.f(false) != 1 || c.f(3, 40) != 2) return 1
    return c.f(22) + c.f(x: true, n: 20)
}
""", status=42)
    run("""
interface Score<T> {
    fun f<U>(x: U): int = 40
    fun f<U>(x: U, n: T = 0): int = n as int
    fun f<V>(x: V, n: double): int = 2
    fun f<int>(x: int, n: double): int = x
}
class Player() : Score<int> {
    fun test(): int = super<Score<int>>.f(false) + f(n: 2, x: true)
}
fun main(): int {
    val s: Score<int> = Player()
    if (Player().test() != 42 || s.f(42, 1.0) != 42) return 1
    return s.f(1) + s.f(x: false, n: 2.0)
}
""", status=42)
    run("""
struct Scope() {
    static fun pick<T>(value: T): int = 40
    static fun pick<U>(value: U, bonus: int): int = bonus
}
fun main(): int = Scope.pick(1) + Scope.pick(bonus: 2, value: true)
""", status=42)
    run("""
class A() {
    fun f<U>(x: U): int = 2
    fun f<U>(x: U, n: int): int = n
    fun f<V>(x: V): int where requires { x + x } = 40
    fun f<val N: int>(): int = N
}
fun main(): int {
    val a = A()
    if (a.f<22>() + a.f(true, 20) != 42) return 1
    return a.f(1) + a.f(false)
}
""", status=42)
    reject("""
struct A() {
    fun f<U>(x: U, y: int): int = 1
    fun f<V>(x: int, y: V): int = 2
}
fun main(): int = A().f(1, 1)
""", "ambiguous call")
    reject("""
interface I {
    fun f<U>(x: U): int = 1
    fun f<V>(v: V): int = 2
}
""", "duplicate declaration")
    reject("""
class A() {
    fun f<U>(x: U, n: int): int = 40
    fun f<V>(x: V, n: double): int = 2
    fun f<int>(x: int, n: int): double = 0.0
}
fun main(): int = A().f(1, 1)
""", "specialization returns")
    run("""
using F = (int) -> int
interface Mapper {
    fun make(n: int): F?
    fun pass(f: F): object
}
class Add(): Mapper {
    override fun make(n: int): F? = { x -> x + n }
    override fun pass(f: F): object = f
}
fun run(mapper: Mapper): int {
    val f = mapper.make(2)
    if (f == null) return 1
    return (mapper.pass(f) as F)(40)
}
fun main(): int = run(Add())
""", status=42)
    run("""
using F = (int) -> int
abstract struct Mapper() { abstract fun pass(f: object): F }
struct Add(): Mapper() { override fun pass(f: object): F = f as F }
fun run(view mapper: Mapper): int {
    val n = 2
    val f: F = { x -> x + n }
    return mapper.pass(f)(40)
}
fun main(): int = run(Add())
""", status=42)
    run("""
concept interface M {
    fun f<T>(arg: T): T
    fun f<T>(arg: T, n: int): T
}
struct B<VV>(val v: VV) {
    fun f<U>(arg: U): U = arg
    fun f<V>(arg: V, n: int): V = arg
}
struct A(): B<bool>(true)
fun run<S: M>(item: S): int = item.f(40) + item.f(2, 0)
fun main(): int = run(A())
""", status=42)
    run("""
concept interface M {
    fun f<T>(arg: T): T
    fun f<T>(arg: T, n: int): T = arg
}
struct A() {fun f<T>(arg:T):T = arg}
fun run<S: M>(item: S): int = item.f(40) + item.f(2, 0)
fun main(): int = run(A())
""", status=42)
    run("""
concept interface M {
    fun f<val N: int>(): int
    fun f<T>(arg: T, n: int): T
}
struct A() {
    fun f<val MN: int>(): int = MN
    fun f<V>(arg: V, n: int): V = arg
}
fun run<S: M>(item: S): int = item.f<40>() + item.f(2, 0)
fun main(): int = run(A())
""", status=42)
    reject("""
concept interface M {
    fun f<T>(arg: T): T
    fun f<T>(arg: T, n: int): T
}
struct A() {
    fun f<U>(arg: U): U = arg

}
fun run<S: M>(item: S): int = item.f(40) + item.f(2, 0)
fun main(): int = run(A())
""", "Unsatisfied requirement")
    reject("""
concept interface M {
    fun f<T>(arg: T): T
    fun f<T>(arg: T, n: int): T
}
struct A() {
    fun f(arg: int): int = arg
    fun f<V>(arg: V, n: int): V = arg
}
fun run<S: M>(item: S): int = item.f(40) + item.f(2, 0)
fun main(): int = run(A())
""", "Unsatisfied requirement")
    reject("""
concept interface M {
    fun f<T>(arg: T): T
    fun f<V>(arg: V): V
}
struct A() {
    fun f<U>(arg: U): U = arg
    fun f<V>(arg: V, n: int): V = arg
}
fun run<S: M>(item: S): int = item.f(40) + item.f(2, 0)
fun main(): int = run(A())
""", "duplicate declaration")
    run("""
class Scale<T>() {
    static fun f<U>(x: U): int = 40
    static fun f<V>(x: V, n: T): int = 2
}
fun main(): int {
    if (Scale.f<int, bool>(false) != 40 || Scale.f(x: 0, n: true) != 2) return 1
    return Scale.f<int>(true) + Scale.f<bool>(1, false)
}
""", status=42)

    run(r"""
var drops = 0
class Payload(val n: int) {
    ~Payload() { drops += 1 }
}
class Base {
    val marker = 87943
    val child = Payload(41)
    mut var label: string = "base"
    mut var extra: Payload? = null
    virtual fun value(): int = this.child.n
}
class Derived<T>(val data: T) : Base() {
    override fun value(): int = super.value() + 1
}

fun exercise(): int {
    val item: Base = Derived<int>(3)
    if (item.marker != 87943 || item.label != "base" || item.extra != null) return 1
    item.label = "set"
    item.extra = Payload(2)
    if (item.value() != 42 || item.extra!!.n != 2 || item.label != "set") return 2
    val plain = Base()
    if (plain.value() != 41 || plain.extra != null || plain.label != "base") return 3
    return 0
}

fun main(): int {
    for (var i = 0; i < 40; i += 1) {
        val result = exercise()
        if (result != 0) return result
        if (drops != (i + 1) * 3) return 4
    }
    return 0
}
""")
