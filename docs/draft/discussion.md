# Jvav design notes

These notes record decisions, alternatives and open questions for J0001R1. Cite the [English draft](J0001R1.pdf) or the [Simplified Chinese draft](J0001R1-zh-CN.pdf) for language rules. Examples illustrate the design. Support depends on the target and compiler revision.

**Decision** marks an agreed choice. **Direction** records a goal whose details can change. **Open** marks a question. **Migration** identifies changes from earlier prototypes.

## Design principles

1. **Zero overhead.** Use the cost of expert hand-written C++ with equivalent semantics and safety as a baseline. Unused features should have no runtime cost. The basic cost model should hold with optimization disabled.
2. **Predictability.** Similar operations should follow consistent rules that readers can infer from declarations and uses.
3. **Low annotation burden.** Infer facts where possible. Ordinary code should need neither manual reference counting nor extra bindings solely to borrow a temporary.

Define behavior and basic costs for separately compiled, unoptimized code first. Required static analysis can participate in type checking. Optional inlining, devirtualization or recovery of erased types cannot change program validity, overload resolution or results.

Programs express values, identity, lifetimes and permissions. The compiler can choose local storage for local lifetimes, transfer unique ownership and count references for dynamic sharing. These choices preserve aliasing, address validity and observable construction and destruction.

## Borrowing and access

See [access and ownership](chapters/access.tex), [parameters and results](chapters/profile.tex) and issues O04, O06 and O09. Treat rebinding, write access, responsibility for destruction and borrow duration as separate questions.

**Decision.** `view` restricts writes and escape. A callee cannot retain the borrow in a global, longer-lived field or escaping closure. It can return a declared borrow. A visible `mut var` field remains writable through a runtime `val`, a `view` parameter or a pointer to a read-only structure. This exception changes neither visibility nor synchronization.

```jvav
struct counter(var value: int) {
    private mut var reads = 0

    view fun get(): int {
        reads++       // Allowed by mut var
        return value  // An ordinary var remains read-only here
    }
}
```

A view can observe writes through other paths. Mamba may pass a small value in a register or borrow a large structure if it preserves identity, writes through aliases, addresses, lifetimes and observable copy and destruction effects.

### Returning a borrow

Ordinary functions, subscripts and dereference operators can return `ref T` or `mut ref T`. The result borrows from an argument or receiver without gaining permissions. In this example `items` is nonempty. Indexing still checks the current count.

```jvav
import std.collections

fun first<T>(ref items: vector<T>): ref T {
    return ref items[0]
}

fun bad(): ref int {
    var x = 42
    return ref x  // Error. Local storage expires on return.
}
```

Reallocation can invalidate the element borrow even while the container lives. Returning an independent integer avoids that dependency.

### Sources of a returned reference

**Decision.** Use `ensures result from` when inference alone cannot describe the source. The word `from` is contextual only here. Fields and elements of a named source qualify. Equal values in distinct locations do not prove a common origin.

| Postcondition | Permitted source |
| --- | --- |
| `ensures result from items` | Parameter `items` |
| `ensures result from this` | Receiver |
| `ensures result from (a, b)` | Either argument |
| `ensures result from (condition ? a : b)` | Only `a` when true, only `b` otherwise |

```jvav
fun identity<T>(ref from: T): ref T
    ensures result from from
{
    return ref from
}
```

```jvav
fun select<T>(ref a: T, ref b: T, condition: bool): ref T
    ensures result from (condition ? a : b)
{
    if (condition) return ref a
    return ref b
}
```

A caller that proves `condition` true only needs to keep `a` valid. Otherwise every possible source must remain valid. Each normal return must satisfy the contract, including returns in implementations and overrides.

### Foreign calls

Jvav module interfaces carry verified source information. For a foreign definition, the binding author guarantees that the declared source is correct. Other safety obligations still apply. An `unsafe` context supplies neither missing source information nor a longer lifetime.

```jvav
extern "C" fun find(ref data: buffer, index: int): ref element
    ensures result from data
```

Here the target C ABI passes the address of `data` and returns the address of the selected element, even for large structures. Declare any index precondition separately. See `resultSource` in the [grammar](chapters/grammar.tex) and the [access rules](chapters/storage.tex).

### Temporary lifetime extension

Binding a local reference to a temporary extends the owner's lifetime to the end of that scope. The same applies through a call if the temporary can be traced. Ordinary invalidation rules continue to apply.

```jvav
ref p = point(10, 20)
println(p.x)

// Assume make_vector() is nonempty and first borrows from it.
ref element = first(ref make_vector())
println(element)
```

```jvav
fun bad(): ref point {
    ref p = point(10, 20)
    return ref p  // Error. The temporary expires in this function.
}
```

### Ordinary and view parameters

Both grant read-only access. An ordinary structure parameter receives a copy or an explicitly moved value. An ordinary class parameter can retain the reference when permitted. A `view` borrows the original without requiring a copy. In the example, `consume` takes ownership at the last use of `data`.

```jvav
struct buffer(var size: int)
fun inspect(data: buffer): int = data.size
fun inspect_view(data: view buffer): int = data.size
fun update(data: mut buffer) { data.size += 1 }
fun consume(data: buffer) {}

fun example() {
    var data = buffer(41)
    inspect(data)
    inspect_view(data)
    update(data)
    consume(move data)
}
```

Either parameter can supply an independent copy when its type permits one. Copying a reference to the same class object preserves the escape restriction.

### Reference declarations

**Decision.** Use contextual `ref` and `mut ref` for aliases, parameters, results and fields. Neither owns storage or permits rebinding. Address-of retains the spelling `&x`. The earlier `T&` and `T&&` spellings were dropped.

A `mut ref` requires writable storage. Assignment replaces the value there, including a stored class reference. A read-only path to a `mut ref` field still prevents writing through it. Only `mut var` declares an exception to read-only access.

```jvav
var a = 1
var b = 2
ref r = a
r = 10         // Error. Read-only reference.

mut ref x = a
x = b          // Write b into a
x += 1         // a is 3, b is 2
x = ref b      // Error. Cannot rebind.

mut ref x = b  // A new alias shadows x
x += 1         // Write to b
```

Mark the argument with `ref` for both `ref source: T` and `mut ref target: T`.

```jvav
fun replace<T>(mut ref target: T, value: T) {
    target = value
}

var n = 1
replace(ref n, 42)  // n is 42
```

**Deferred.** Reference types as template arguments, such as `Vector<ref Point>`. A function template can already take `mut ref target: T` or return `ref T` with an ordinary type argument.

### Copying and moving reference fields

A copied field retains the same target. A writable reference does not imply exclusive ownership. Both paths must respect active borrows.

```jvav
struct counter(mut ref value: int)

var n = 0
var a = counter(ref n)
var b = a
a.value++
b.value++
println(n)        // 2
var c = move a    // a expires. Both b and c refer to n.
```

Moving transfers the reference and invalidates the source. Neither operation copies or retains the target. Destruction leaves it alone.

**Direction.** Track origins per field through copying, moving and returning, using the same source contracts across modules. A result may refer to caller storage, but cannot outlive local storage it borrows.

### Local bindings

`val` and `var` introduce independent bindings. A `val` fixes a scalar or structure value, a class reference or a pointer address. Ordinary structure fields become read-only. Accessible mutable members of a referenced object and writable pointees can still change. Copying cannot increase permissions.

```jvav
class user(val id: int, var name: string)
struct session(val owner: user)

var current = user(1, "Alice")
val saved = session(current)
saved.owner.name = "Bob"       // Both paths see the new name
current = user(2, "Carol")     // saved.owner still denotes the first user
saved.owner = current          // Error. Cannot replace owner.

fun inspect(u: view user) {
    val other = u
    other.name = "Bob"         // Error. The read-only restriction still applies.
}
```

**Migration.** Use `ref b = a` to follow reassignment of `a`. Replace the prototype's `val&` with `ref` or `mut ref` according to the required permissions.

### Memory access and bounds

See [storage](chapters/storage.tex), [safety contracts](chapters/contracts.tex) and [typed allocation and byte operations](chapters/library.tex). Taking or copying an address, preserving qualifiers and explicitly converting between pointers and integers leave the target untouched. A lossless round trip preserves existing permissions. A null check alone cannot establish liveness. Local `unsafe` can cover an unproved raw access, while type, lifetime, read-only and known bounds violations remain errors. Device access requires explicit `unsafe`.

**Direction.** Loop facts must hold on entry and every back edge. A `for` update runs on `continue`. A `do` body cannot assume its final condition on the first iteration. Unsigned wraparound can make `index + 1 < length` true for an invalid index. Prove `offset <= length` and then `count <= length - offset`.

**Open questions**

- Should dynamic arrays require static bounds proofs at every level? Under `expr.array`, nonconstant indices can still be checked at runtime.
- When does a partial byte write leave a readable value? One option permits copying complete representations of initialized scalars of the same type, excluding managed handles. Compile-time dereference could use evaluation-local object identities and offsets without reading host addresses.
- How should a target declare device widths, alignment and address spaces (O20, O22)? `*status |= mask` reads before writing. `*status = mask` only writes. This matters for read side effects and write-one-to-clear registers. Volatility cannot replace a device barrier. Integer addresses require a permitted mapping. Foreign interfaces must specify length, nullability, retention and release duties. A call alone cannot guarantee that managed objects stay alive.

### Node ownership in linked lists

**Direction.** A container can offer `remove_first(list, key)` with a mutable borrow limited to the call. Assume private links, structure borrows and node destruction. Every non-null link points to a live node belonging to a single acyclic list. Only the container owns and updates nodes. Copying a pointer transfers no ownership (O04, O09).

```jvav
fun remove_first(list: mut linked_list, key: int): bool {
    var link: node** = &list.head
    // link points to the head slot or the surviving predecessor's next slot.
    unsafe {
        while (*link != null) {
            val current = *link
            if (current.value == key) {
                *link = current.next
                destroy_node(current)
                return true
            }
            link = &current.next
        }
    }
    return false
}
```

The pointer slot handles removal at the head and in the middle with the same assignment. Unlink before release and return immediately. The container guarantees liveness. The null check only detects the end.

Prevent shallow copies that would create a second owner, callbacks that can reenter and remove nodes, and safe access to removed nodes through stale addresses. Return a value or limit element borrows to a single call. Exposing unrestricted link mutation or destruction requires exposing the corresponding obligations.

For doubly linked lists, update both neighbors and any affected head or tail before release. Specify invalidation for iterators that survive a call. See `lib.iterable` for the current collection rules.

## Objects, inheritance and interfaces

See `temp.interface`, `temp.dynamic`, `temp.class`, `storage.handle`, `storage.access` and O21.

- **Decision.** Ordinary `interface` covers explicit implementation, template constraints and runtime dispatch. Retire `dynamic interface`. Use `concept interface` for structural matching at compile time. Interfaces support multiple inheritance and default methods. Resolve conflicts explicitly with `super<I>`.
- Structures derive from structures, classes from classes. Both can implement the same interfaces. A class can have one direct base and multiple interfaces. Inheritance is open unless marked `final`. Abstract classes and methods can use `super`.
- Methods use static dispatch by default. Use `virtual` for dynamic dispatch. Abstract methods and ordinary interface instance methods without their own template parameters are implicitly virtual. Implement or override explicitly with `override`. A `final override` closes that slot. A proven unique target can be devirtualized.
- Type templates can forward or fix base arguments, implement interfaces and participate in runtime polymorphism. Preserve complete instance identity, value arguments, partial and full specializations and dispatch through base or interface arguments. Field and property overrides remain deferred.

```jvav
interface reader<out T> {
    fun read(): T
}

class box<T>(val value: T) : reader<T> {
    override fun read(): T = value
}
```

**Direction.** Share construction, destruction, access, inheritance, abstraction, overrides and template facilities. Structures retain value semantics and deterministic lifetimes. Classes retain identity and can use shared ownership. Ordinary structures should keep native layout without paying for virtual dispatch in nonvirtual inheritance.

**Open.** How do polymorphic layout, offsets and the C ABI interact? Keep ownership conversions independent of inheritance restrictions.

### Overrides and variance

Generic types are invariant by default. Initially only ordinary interfaces can specify covariance (`out`) and contravariance (`in`), subject to safe reference conversions. Function types and overrides permit contravariant parameters and covariant results.

Preserve parameter count, order and passing modes. Exclude slicing, numeric and user conversions. A `mut ref` target is invariant. Names can differ. Use the static receiver type for lookup, overload selection, named arguments and defaults. Overrides inherit defaults and cannot redeclare them. Dispatch selects the implementation.

An override preserves visibility, `pure`, `noexcept`, `view` and the inherited contracts, including borrow sources. It may weaken preconditions or strengthen postconditions. It cannot widen the exception set. A nonvirtual method cannot be hidden by an identical signature. Other overloads join the inherited set.

```jvav
class food {}
class meat : food() {}
class vegetable : food() {}

class animal {
    virtual fun eat(portion: meat) {}
    virtual fun eat(greens: vegetable) {}
}

class dog : animal() {
    override fun eat(item: food) {}
}

val d = dog()
val a: animal = d
a.eat(portion: meat())
a.eat(greens: vegetable())
d.eat(item: food())
```

One override can satisfy several contracts if it satisfies each independently. All three calls select `dog.eat` without runtime argument overload selection. Compatible dispatch slots can share code.

Interfaces with associated types or `Self` remain usable as constraints. Check runtime calls member by member. Reject calls that require unavailable concrete type information.

**Open.** Which default applies through a derived type when overridden declarations disagree?

### Structure conversion by value

Implicit slicing is forbidden in initialization, assignment, argument passing and return, including for nonvirtual bases. An explicit base copy requires an accessible copy constructor. A `ref` or `view` to the base preserves the complete object and dynamic dispatch.

```jvav
struct point2d(val x: int, val y: int)
struct point3d(x: int, y: int, val z: int) : point2d(x, y)

val p = point3d(1, 2, 3)
val a: point2d = p    // Error. Implicit slicing.
val b = point2d(p)    // Explicit copy of x and y only
ref c: point2d = p    // Borrow the base subobject of p
```

### Method templates and virtual dispatch

Virtual and abstract methods may use enclosing template parameters but cannot introduce their own, even with whole-program visibility. Method templates dispatch statically. In ordinary interfaces they require default implementations and cannot be overridden. A concept interface can require one without providing a body.

```jvav
interface reader<T> {
    fun read(): T
    fun read_as<U>(): U = read() as U
}

fun read_number(r: reader<int>): double = r.read_as<double>()
```

The call instantiates `read_as` with `T = int` and `U = double`. Its call to `read()` still dispatches on the object behind `r`.

Different primary method templates may share a name, each with specializations and constraints. Parameter names alone cannot distinguish them. At one lookup level try ordinary methods first unless template arguments are explicit. Instance calls infer enclosing arguments from the receiver and bases. Static calls list them before method arguments, as in `A.f<int, bool>(true)` for `A<T>` and `f<U>`.

Check each concept requirement separately. `fun f<U>(arg: U): U` can satisfy `fun f<T>(arg: T): T`. An integer-only overload cannot. A separate two-parameter requirement needs a matching implementation too.

### Object and runtime type information

Scalars, structures, classes, enums, arrays and functions can use `object` without explicit inheritance or an extra header. Structure copies retain value semantics and class references retain identity.

**Decision.** Like `std::any`, owning `object` requires a copy-constructible payload even for moves, in-place construction, assignment and container insertion. For a class this means copying its reference. Borrowed `view object`, `ref object` and `mut ref object` can refer to move-only values subject to ordinary permissions and lifetimes.

```jvav
// Assume file is move-only and inspect takes view object.
val handle = file("log.txt")
inspect(handle)                   // Temporary borrow
val owned: object = move handle   // Error. file has no copy constructor.
```

**Trial representation.** Use two machine words. One points to shared type information for dispatch, copying, moving and destruction. The other stores an inline value, class reference or pointer to separate storage. This works with an open set of types. The cross-module ABI remains unsettled.

Concrete types retain their native layout. Borrowing can pass an address and descriptor without allocating or copying a payload. Inline storage depends on size, alignment and move semantics. Separate storage preserves value semantics and any dynamic allocation is subject to `noalloc`.

```jvav
struct point(val x: int32, val y: int32)
struct bounds(val low: point, val high: point)

val items = vector<object>()
items.push_back(42)
items.push_back(point(1, 2))
items.push_back(bounds(point(0, 0), point(4, 5)))
```

Assuming eight-byte words and pointers, natural alignment and byte-relocatable structures, the three occupied slots take 48 bytes. The integer and eight-byte `point` fit inline. `bounds` needs 16 extra bytes. This excludes the container, spare capacity, allocator overhead and shared descriptors. An ordinary `vector<point>` still uses eight bytes per element.

[Vector storage](../../src/stdlib/collections/vector.jvav) and [element lifetime operations](../../src/stdlib/memory/allocator.jvav) must respect each payload's descriptor, including stable-address and move requirements. Never release the descriptor as an object handle.

**Decision.** `object` supplies no universal `==` or derived `!=`. Resolve comparison from static operand types and visible declarations. Missing comparison is a compile-time error even if optimization recovers both payload types.

```jvav
// Assume no additional comparison operators.
val a: object = 42
val b: object = 42
val same = a == b  // Error even though both came from int.

fun equal<T, U>(a: view T, b: view U): bool = a == b
```

`equal` can use comparison for suitable template arguments. Narrow erased values to comparable types first.

**Deferred.** Universal `object.to_string()`. Keep concrete conversions and [direct buffered output](../../src/stdlib/io/print_buffer.jvav). `print` and `println` can avoid temporary strings. A caller-supplied destination for `format_to` remains an option.

#### Pointers and type information

`object*` addresses object storage whose descriptor identifies the payload. `void*` carries only an untyped address. Both fit one pointer. The design discussed here requires explicit `unsafe` conversions in either direction, preserving the address and descriptor without extracting the payload.

```jvav
var value: object = 42
val p: object* = &value
unsafe {
    val raw = p as void*
    val restored = raw as object*
    println((*restored) is int)  // true
}
```

Casting an integer's address through `void*` cannot manufacture valid `object` storage. Access requires a live, aligned object. Follow the [pointer rules](chapters/storage.tex) for extent, permissions and lifetime.

#### Cross-module identity

Identify a type by its declaring package, module, declaration and complete arguments, including values. `is`, `as` and `as?` must recognize a shared instance across modules. Identical spelling and layout do not merge declarations. ABI-incompatible modules cannot assume interoperability.

**Direction.** Unify descriptors when linking or loading. Pointer equality can then establish an exact match. Otherwise compare complete identities. Types unused by runtime type operations need no full reflection metadata.

### Compile-time reflection

Keep runtime information for polymorphism, type tests, casts and erasure. Compile-time reflection alone requires no runtime member tables or names. Runtime `get_type()`, first-class runtime `Type` values and named dynamic access, invocation and construction remain deferred.

`typeof` accepts a type, instance, template type parameter or expression. `Point.fields` retains ordinary static lookup.

```jvav
constexpr val t = typeof(Point)
constexpr val fields = typeof(Point).fields
constexpr val points = typeof(Vector<Point>)
```

`typeof(T)` keeps the complete arguments. `typeof(expr)` checks without evaluation and reports the static type, here `Animal`.

```jvav
val animal: Animal = Dog()
constexpr val declared = typeof(animal)  // Animal
val dog = animal is Dog                  // true
```

See `temp.reflect` for descriptor attributes. Enumerate inherited and static fields base first, then in declaration order. Methods retain overloads, list a shared override once and omit overridden declarations. Query `base.methods` for originals. Constructors belong to the queried type. The `all_` queries remove the [visibility filter](#member-access) without conferring access.

```jvav
fun print_fields<T>(obj: view T) {
    for constexpr (field in typeof(T).fields) {
        if constexpr (!field.is_static) {
            println(field.name, " = ", field.get(obj))
        }
    }
}
```

The loop selects visible instance fields at compile time. Reads and output occur at runtime. For the following example, `field` describes a private `count` obtained from `typeof(counter).all_fields`. The caller has no grant and `c` is writable.

```jvav
val n = field.get(c)                 // Error. The field is inaccessible.
unsafe {
    val previous = field.get(c)     // Allowed
    field.set(c, previous + 1)      // Allowed
}
```

Check access at `get`, `set` or `invoke`. Explicit `unsafe` can bypass reflected visibility alone. Named access, typing, write permissions, initialized `val` fields, borrowing and lifetimes keep their usual rules. Reflected calls and construction resolve at compile time and preserve virtual dispatch.

### Hashing

`object` provides no universal `hash_code()`. The `Hashable` concept checks the operation statically. The library covers basic types. User types can supply the method without declaring an interface or introducing dispatch.

```jvav
concept interface Hashable {
    fun hash_code(): usize
}

struct point(val x: int, val y: int) {
    operator ==(a: point, b: point): bool = default
    fun hash_code(): usize = default
}
```

Structures may default to fieldwise hashing. Default hash containers require comparable, hashable keys with identical hashes for equal keys. Merely storing or passing a value imposes no hash requirement.

## Member access

Access applies per member, including constructors. Without `friend` the default is `public`. File-private access remains separate. A type may access private members of other instances of itself. A same-file extension gains no special member access.

| Modifier | Access outside the declaring type |
| --- | --- |
| `private` | None |
| `private protected` | Derived types in the module |
| `protected` | Derived types |
| `internal` | Same module |
| `protected internal` | Same module or derived types |
| `public` | Anyone with access to the type |

### Member-specific grants

Contextual `friend` adds access to the following member only. Require explicit visibility, as in `friend(renderer) private var handle: int`. List types, functions or methods separated by commas. A name grants the overload set. Parameter types select one overload.

```jvav
class texture {
    friend(renderer) private var handle = 0
    friend(renderer, debugger) protected var state = 0
    friend(renderer.draw) private var draws = 0
    friend(render(texture)) internal var flags = 0
    friend(load_texture) private texture(path: string) {}
}
```

Grants are neither inherited, transitive nor reciprocal.

### Templates, derived types and modules

Instances from one template definition share private access. Separately defined full and partial specializations have independent access.

A derived type `D` exercising protected access uses itself or a receiver statically typed as `D` or a subtype. Base and sibling receivers need another grant, such as same-module `protected internal`.

Mamba and KDJ define independent compilation modules. `internal` spans files and namespaces within one module. Shared namespaces and static linking cannot merge access rights. Inlining preserves the original access site.

## Construction and field initialization

See `storage.construct`, `expr.args` and `expr.overload`. A primary constructor follows the type name and template parameters. Its `val` and `var` parameters declare fields. Other parameters only participate in initialization. Omit an otherwise empty type body. Evaluate explicit arguments in source order and defaults in parameter order using ordinary named argument and overload rules.

Initialized fields can infer their types and read earlier initialized fields. Without a constructor, construction is fieldwise. Use the type name for a constructor. Delegate with `: this(...)` without cycles. Initialize the base in the inheritance list with a primary constructor or via `: super(...)` otherwise.

Construct the base, initialize primary parameter fields, run field initializers and `init` blocks in source order, then execute delegating bodies. First assignment constructs directly in uninitialized field storage, including for immovable members. Each `val` must be initialized exactly once on normal completion.

Mamba checks `return` and `return this` like fallthrough. Constructors cannot substitute another object. At handler entry, consider field completion at each possible throw site.

```jvav
class point(val x: int, var y: int = x)

struct rectangle(val width: int, val height: int) {
    val area = width * height
    val perimeter: int

    init {
        perimeter = (width + height) * 2
    }

    rectangle(side: int) : this(width: side, height: side)
}
```

### Dispatch and exceptions during construction and destruction

For both structures and classes, direct and indirect virtual calls on the object dispatch at most to the active layer. If both layers call `speak()` during initialization and destruction, the order is base, derived, derived, base. Reading an uninitialized field or invoking a still-abstract method is a compile-time error.

A throwing constructor cleans up completed members and bases in reverse completion order. The incomplete object skips its own destructor. Destructors are implicitly `noexcept` and must handle any [escaping exceptions](chapters/exceptions.tex) internally. Final release through a base runs the full chain starting at the actual type without an explicit virtual destructor.

## RAII, copying, moving and shadowing

Write a destructor as `~T()` without repeating template arguments. Structures follow scope lifetime. Classes are destroyed on last release. Normal, early and exceptional exits all run cleanup. Execute the derived destructor body first, clean members in reverse completion order and destroy the base last.

Use a `view` source for copy construction and `move` for move construction. Contextual `= default` requests generation and `= delete` prohibits the operation. Moves are destructive and implicitly `noexcept`. The moved binding cannot be reused, reassigned or destroyed. A conflicting borrow still needed later prevents the move.

**Implementation.** Mamba emits direct reverse cleanup for statically known completion order. When paths differ for fields with lifetime operations, it can record field indices after the last field. These contribute to `sizeof` while preserving field offsets. The external ABI remains open (O21).

### Generated operations

Generated and defaulted operations require support from every field and base. Copying a class reference preserves the object.

| Structure declaration | Copy construction | Move construction |
| --- | --- | --- |
| No custom copy, move or destruction | Generated | Generated |
| Custom destructor | Suppressed | Eligible |
| Custom copy | Custom | Eligible |
| Custom move | Suppressed | Custom |
| Deleted copy | Forbidden | Ordinary rules |
| Deleted move | Ordinary rules | Forbidden |

```jvav
struct file(val fd: int) {
    ~file() { close(fd) }
}

val a = file(3)
val b = a       // Error. Custom destruction suppresses implicit copying.
val c = move a  // c takes over. a will no longer close the file.
```

An `explicit buffer(view other: buffer)` requires `buffer(source)`. Default copy and move assignment first prepare the replacement. Failure leaves the old value intact. On success destroy the old value and install the new one. Intermediate storage may be elided if observable behavior is preserved.

### In-place construction and return

Address-sensitive types can delete moves. Direct construction of a same-type result uses the final destination even with optimization disabled, without requiring copying or moving.

```jvav
struct mutex {
    mutex() {}
    mutex(view other: mutex) = delete
    mutex(move other: mutex) = delete
}

fun create_mutex(): mutex {
    return mutex()
}
```

For named local owners prefer direct construction in the result slot, then automatic move, then a permitted copy. Borrowed parameters cannot move automatically.

### Local shadowing

Resolve the initializer in the old scope before introducing a new local. The new binding may change type or mutability. Shadowing preserves destruction timing. Reuse storage only after its prior use ends and only if layout, addresses and borrows allow it.

```jvav
fun update() {
    val guard = mutex.lock()
    val guard = 42
    modify_data()  // The original guard still holds the lock
}

val data = read_bytes()
val data = decode(move data)
val data = parse(move data)
```

## Numbers and conversions

`float` uses binary32 with suffix `f` or `F`. Unsuffixed floating literals use binary64 `double`. Use the wider floating type for mixed floating operands. A mixed integer must convert exactly to the existing floating type. `int16 + float` gives `float`. Arbitrary `int32 + float` needs an explicit conversion. Constants and contract bounds can establish exactness.

Binary32 exactly represents full signed widths through 25 bits and unsigned widths through 24. For binary64 the limits are 54 and 53. Individual larger values can still fit.

Use `x as T` for conversion and `T(...)` for construction. Floating-to-integer `as` truncates toward zero and saturates. Infinities map to the corresponding limits and NaN to zero. Checked `as?` returns absence for inexact or failed conversions, including known failures during constant evaluation.

```jvav
val a = 3.75 as int       // 3
val b = 3.75 as? int      // Absent
val c = 42.0 as? int      // Present, 42
val d = 300 as? uint8     // Absent, out of range
val e = 16777217 as? float // Absent, inexact
val f = 16777218 as? float // Present, exact
val port = input as? uint16 ?: return
val dog = animal as? dog_type ?: return
```

Checked integer conversions reject NaN and infinities and map negative zero to zero. Floating conversions preserve signs of infinity and zero. A NaN remains a NaN without a payload guarantee.

Use `is` and `!is` for dynamic tests and `T is I` for compile-time checks. Upcasts are implicit. A failed dynamic `as` throws. Successful `as?` preserves identity. Interfaces can cross-cast through an implementation. Complete template identity participates.

**User conversions.** Conversion operators are implicit unless marked `explicit`. Ordinary constructors do not introduce implicit conversions. Initialization, assignment, calls, return and built-in operator selection can use one user conversion per implicit sequence. Exact matches win and ambiguity is an error. Type tests never invoke these conversions.

```jvav
struct meter(val value: double) {
    operator(x: double): meter = meter(x)
    explicit operator(x: meter): double = x.value
}
```

Both casts use the same conversion operator. `as?` evaluates the source once and propagates its errors. It handles catchable exceptions from the conversion itself as [`try?`](chapters/exceptions.tex) does, removing them from the escaping set.

```jvav
// Assume a conversion from text to int and read_text() returning text.
val a = read_text() as? int        // Read errors propagate. Conversion errors give absence.
val b = try? (read_text() as int)  // Either failure gives absence.
```

Raw pointer reinterpretation uses `unsafe (p as int*)` or `unsafe (p as? int*)`. Checked conversion can reject misalignment and insufficient known extent. Success cannot establish a live target object or extend permissions or lifetime.

**Migration.** Replace C-style casts in sources and generated code. Watch for pointer suffixes adjacent to multiplication and optional suffixes adjacent to conditional selection.

## Optionals and symbolic reasoning

**Direction.** Generalize `T?` while preserving every state of `T??`. Prefer spare representations or inline tags over mandatory allocation. `expr!!` checks and unwraps one layer immediately. `?:` tests presence, evaluates the left once and skips the fallback on success.

`(int?) -> int?` is a present function. `((int) -> int)?` or `F?` with `using F = (int) -> int` makes the function optional. `f?.(x)` skips argument evaluation on absence. A known-present function can use `f(x)`. Foreign callbacks retain their ABI.

Allow implicit wrapping, with no implicit unwrapping to satisfy initialization, assignment, calls, returns or operator selection. Overloads accepting optionals remain eligible. Branches, short-circuiting, early exits, contracts and successful checks can narrow stable reads. Reconsider proofs after writes, alias mutation or calls.

```jvav
fun consume(x: int) {}

fun example(x: int?) {
    val a = x          // int?
    val b: int = x     // Error
    consume(x)         // Error
    val c = x + 1      // Error. Integer addition rejects int?.
    consume(x ?: 0)    // Default to zero
    consume(x!!)       // Throw on absence
}

fun increment(x: int?) {
    if (x != null) {
        val n: int = x  // x has narrowed to int
        consume(x + 1)
    }
}
```

For `user: User?`, `user.name` checks presence. Assigning `user` directly to a `User` still needs proof. Missing payloads in ordinary access or `!!` and failed dynamic casts raise catchable exceptions. Escaping checks contribute to `noexcept`. The existing `try!` still turns an unhandled exception into an uncatchable failure.

`?.`, `?[i]` and `?.(args)` skip subsequent access, indices, arguments and assignment operands on absence. Ordinary dots can continue a present chain. Parentheses end it. Bounds checks remain and chaining adds no redundant optional layers.

```jvav
val user = find_user(id)!!
prepare()
println(user.name)

val city = find_user(id)?.address?.city ?: "unknown"
```

**Migration.** Use contextual `null`. For `int*?`, `null` denotes outer absence and `null as int*` can wrap a present null pointer.

**Open.** Diagnostics for guaranteed failure and the spelling of coalescing assignment.

## Expressions and control flow

Evaluate only the chosen arm of `condition ? a : b`. Value-producing `if / else`, exhaustive `match` and `try / catch` can use blocks whose final expression supplies the result. Use `do { ... }` for a standalone block, preserving array and closure syntax.

`return`, `throw`, `break` and `continue` have type `never`. Use the existing loop forms. A `break expr` supplies a value to the nearest loop. A line break immediately after `break` or `return` leaves it without an operand.

| Reachable normal exits | Result |
| --- | --- |
| All supply values | Common type `T` |
| Values and possible fallthrough or bare exit | `T?` |
| All lack values | `void` |
| None | `never` |

```jvav
val largest = a > b ? a : b
val found = for (item in items) {
    if (item.id == id) break item
} ?: return

val number = while (true) {
    val n = read_number()
    if (n > 0) break n
}
```

See `expr.control`, `expr.loop` and `expr.general`. Reachability and typing are independent of optimization.

### Compile-time loops

`for constexpr` expands known integer ranges, packs and [reflection queries](#compile-time-reflection) in order, in fresh scopes with potentially different types. Empty sources instantiate nothing. The binding denotes a constant or current type as appropriate. Expanded statements can still consume runtime data and perform side effects.

```jvav
for constexpr (i in 0..<4) {
    println(i)
}

fun print_types<T...>() {
    for constexpr (t in T) {
        println(typeof(t).name)
    }
}
```

[Parameter packs](chapters/templates.tex) also support `for (x in args)`. Both forms obey ordinary transfers, including value-carrying breaks and returns from the enclosing function.

A transfer known to execute at compile time suppresses instantiation of the skipped code. A required `break` stops expansion. A required `continue` skips only the remainder of that iteration. Runtime-dependent transfers still require subsequent code to type-check.

```jvav
fun print_prefix(n: int) {
    for constexpr (i in 0..<8) {
        if constexpr (i == 4) break
        if (i >= n) break
        println(i)
    }
}
```

Only iterations 0 through 3 instantiate `println(i)`. Calling `print_prefix(2)` prints 0 and 1. A surrounding runtime condition on `n` would prevent even an inner `if constexpr` from proving that the first break must execute.

## Operator overloading

Declare `operator` without `fun` at top level or inside a type. Templates and constraints apply. Spell out operands except that members `[]`, `[]=` and `()` may omit the receiver. Provide a reverse overload explicitly for the other operand order.

Derive `!=` from `==`, relational comparisons from `<=>`, and compound assignments from arithmetic, bitwise and shift operations. Explicit overloads win. Compound assignment cannot supply a missing binary operator. Addition and subtraction cannot supply increment or decrement.

Use ordinary overload selection across visible top-level and member candidates. Exact matches beat conversions. Location breaks no ties. Ambiguous calls fail. Multidimensional indexing, calls, dereference, unary operations and increment and decrement are supported. Address-of, short-circuit logic, simple assignment, member access, optional operations and the conditional operator retain built-in semantics.

```jvav
struct vector2(val x: double, val y: double) {
    operator *(v: vector2, s: double): vector2 =
        vector2(v.x * s, v.y * s)

    operator *(s: double, v: vector2): vector2 = v * s
}
```

### Equality and ordering

Explicitly default `operator ==(a: point, b: point): bool = default` to compare the base first, then fields in declaration order. Stop at the first mismatch. Diagnose the specific incomparable base or field when the comparison is needed, including at template instantiation.

Only an explicit `<=>` defines ordering. Its `ordering` result determines the following comparisons.

| Result | True relations |
| --- | --- |
| `less` | `<`, `<=` |
| `equal` | `<=`, `>=` |
| `greater` | `>`, `>=` |
| `unordered` | None |

**Deferred.** Fieldwise `<=> = default` and synthesis of equality from it.

### Indexed access

| Operators | Read | Write |
| --- | --- | --- |
| `[]` returning `T` | Independent value | Forbidden |
| `[]` returning `ref T` | Original element | Forbidden |
| `[]` returning `mut ref T` | Original element | Through the reference |
| Both | `[]` | Prefer `[]=` even with a writable reference |
| Only `[]=` | Forbidden | `[]=` |

In `bits[next()] ^= true`, read a Boolean, compute and write back the bit. Compound assignments and increments evaluate the receiver and each index once, retaining the same location.

Addresses and borrows require real storage. A writable element reference allows `points[i].x = 42`. A structure returned by value requires explicit read, modification and writeback even with `[]=`. Whole-element assignment remains available. A simple integer read needs no intermediate reference.

## Data enumerations

Cases can name types. Match by case name or destructure with `val`. A successful branch gives its guard and body the narrowed receiver `this` and any destructured bindings.

Evaluate the subject once and try branches in order like `if / else if`. Matching introduces no extra copying, moving or borrowing. `message.write -> println(it)` passes the payload like `if (msg is message.write) println(msg.it)`. A mutating guard invalidates contradictory narrowing facts.

Cases may define methods. Locals take precedence over members. Use `this.x` to disambiguate. A single unnamed payload `write(string)` means `write(it: string)`. Use `this.it` if a nested closure shadows it. Name all fields in a multi-field payload.

```jvav
enum message {
    quit,
    write(string),
    move(x: int, y: int) {
        fun is_origin(): bool = x == 0 && y == 0
    }
}

match (msg) {
    message.quit -> exit()
    message.write if it.empty() -> println("empty")
    val message.write(text) -> println(text)
    message.move -> {
        if (is_origin()) println("origin")
        move_to(x, y)
    }
}
```

In `message.move`, `is_origin()` uses the narrowed receiver. Nested matches shadow `this`. Save `ref outer = this` when both are needed.

Enum and Boolean matches must be exhaustive in both statements and expressions. A failing guard continues the search. Guarded arms give no exhaustiveness credit. Reject duplicate unguarded and fully covered arms. Expressions over open domains such as integers or strings need a fallback. Use ordinary common-type deduction.

**Migration.** Replace `data(int, string)` with `data(size: int, content: string)`. Keep `val event.data(n, _) -> n` or use `event.data -> this.size`.

### Case types and local bindings

`val` and `var` infer the specific case type. Annotate the enclosing enum to switch cases later.

```jvav
val initial = message.move(10, 20)  // message.move
var point = message.move(10, 20)    // message.move
point = message.move(30, 40)        // Allowed
point = message.quit                // Error

var current: message = message.move(10, 20)
current = message.quit              // Allowed
```

Cases widen implicitly to the enum. Use `is`, `as`, `as?` or narrowing in the other direction. Distinct cases of one enum share the enum as a branch result type.

### Payload lifetime and layout

Construct, copy, move and destroy only the active payload. Use a tag and storage sized and aligned for the largest requirements. Spare payload representations can encode the case. The enum adds no implicit heap allocation or C ABI promise.

### Generic case inference

A standalone case requires only the parameters it uses. Infer the remaining arguments for the whole enum from a target type or other branches.

```jvav
enum result<T, E> { ok(T), err(E) }

val success = result.ok(42)              // result.ok<int>
val failure = result.err("oops")         // result.err<string>
val a: result<int, string> = success
val b: result<int, string> = failure
val outcome = condition ? success : failure  // result<int, string>
```

If a method of `ok` uses `E`, the case also depends on `E`.

### Indirect storage

The library's [`indirect<T>`](../../src/stdlib/memory/indirect.jvav) owns separate storage. It copies according to `T`, transfers storage on move and destroys and releases it on final cleanup. Mamba needs no special case for the name.

```jvav
struct node {
    val value: int
    var next: indirect<node>?
}
```

Use the [allocator](../../src/stdlib/memory/allocator.jvav), in-place construction and explicit destruction. The wrapper layout can be known before the complete layout of `T`. Allocation needs both.

### Member lookup and automatic dereference

Lookup starts at `p` for `p.member` and one level deeper for `(*p).member`. At each level first consider ordinary members, built-ins and extensions. Only a missing name allows another step through unary `operator *` returning `ref T` or `mut ref T`. By-value results require explicit dereference.

Stop at the first matching name. Bad arguments, inaccessible members, ambiguity and cycles are errors. Automatic and explicit dereference share permissions and lifetimes.

For `indirect<indirect<point>>`, assume all layers have `size()` and only `point` has `x`.

| Expression | Selected member |
| --- | --- |
| `p.size()` | Outer wrapper |
| `(*p).size()` | Inner wrapper |
| `(**p).size()` | Point |
| `p.x`, `(*p).x`, `(**p).x` | Same field after two, one or zero automatic steps |

Assignment uses the explicitly designated location. `p = other` assigns the wrapper. `*p = other` assigns one level deeper.

### Recursive layout

Both [enum payloads](chapters/profile.tex) and [structure fields](chapters/storage.tex) require finite size. Direct and indirect by-value cycles fail even under `?` because a present payload must fit. Break the cycle explicitly. Class fields already hold references.

```jvav
struct bad_node { var next: bad_node? }              // Error
struct node { var next: indirect<node>? }           // Allowed
class linked_node { var next: linked_node? }        // Allowed

enum list {
    end,
    cons(head: int, tail: indirect<list>)
}
```

See the [linked list example](../../src/mamba/tests/features/sum.py) for named payloads, explicit indirection and the direct recursion diagnostic.

## Outstanding language questions

1. External layout, field offsets and C ABI for inherited and polymorphic records. The two-word `object` layout remains provisional.
2. Omitted arguments through a derived type when multiple overridden declarations disagree on defaults.
3. Diagnostics for provably failing optional checks and whether to support coalescing assignment.

## Standard library API proposal

These plans describe future interfaces. See the [standard library guide](../../src/stdlib/README.md) for available operations.

### Choosing a package

Start with the domain of the data. Group frequently combined operations that follow the same rules. Put independent protocols, execution models and optional algorithm families in subpackages. Importing a parent leaves its children unimported.

| Domain | Current entry points | Planned extensions |
| --- | --- | --- |
| Text | `std.text`, `std.text.ascii`, `std.text.utf8` for scalar traversal and validation, `std.text.encoding` for binary conversions | `std.text.regex`, `std.text.unicode`, `std.text.locale` |
| Structured data | No general serialization interface yet | `std.serialization` for field mapping and `std.serialization.json` for JSON syntax and values |
| Mathematics | `std.math`, `std.math.bit`, `std.math.random`, `std.math.complex` | Big integers, decimals, complex transcendental functions and linear algebra |
| Collections | `std.collections` for containers and `std.collections.sequence` for lazy operations | Keep cross-container algorithms in `std.algorithm` |
| Concurrency | `std.concurrency.async`, `std.concurrency.coroutine`, `std.concurrency.atomic` | `std.concurrency.thread`, `std.concurrency.sync` |
| Time | [`std.time`](../../src/stdlib/README.md#time) for intervals, monotonic instants, Unix timestamps and stopwatches | Calendar arithmetic and time zones |
| Output | `std.format`, `std.format.integer`, `std.io`, `std.io.compression` including streaming | `std.io.logging` |
| Systems | `std.system`, its platform subpackages, `std.system.dynamic_library`, [`std.system.process`](../../src/stdlib/README.md#child-processes), `std.io.file` and `std.io.filesystem` | Typed dynamic library symbols |
| Networking and cryptography | `std.network`, its protocols including `std.network.udp` and `std.network.websocket`, `std.cryptography` and its `primitives` subpackages | Deadlines and cancellation |

For a pattern search inside a JSON string, `std.serialization.json` would decode escapes and `std.text.regex` would search the decoded text. Match offsets would refer to that text. Indexing the original JSON file would require a separate offset mapping.

Design references include Kotlin [Regex](https://kotlinlang.org/api/core/kotlin-stdlib/kotlin.text/-regex/) and [JSON serialization](https://kotlinlang.org/api/kotlinx.serialization/kotlinx-serialization-json/kotlinx.serialization.json/), Java [atomic](https://docs.oracle.com/en/java/javase/21/docs/api/java.base/java/util/concurrent/atomic/package-summary.html) and Go [math/bits](https://pkg.go.dev/math/bits) and [math/rand](https://pkg.go.dev/math/rand). Jvav's import rules determine which names belong at the domain entry point.

### Choosing an interface

A caller loading configuration should be able to specify the URL, timeout and target type. The following synchronous and asynchronous forms are proposed.

```jvav
import std.concurrency.async
import std.network
import std.serialization.json
import std.time

fun load(url: string_view): config {
    val text = try https.get_string(url, timeout: seconds(5))
    return try json.decode<config>(text)
}

async fun load_async(url: string, cancel: cancellation_token): awaitable<config> {
    val text = await https.get_string_async(url, timeout: seconds(5), cancel: cancel)
    return try json.decode<config>(text)
}
```

Use the existing `https.get(url)` and inspect `status_code` to read a 404 body. Reuse an `http_client` for repeated requests with the same trust roots and response limits. The proposed `client.open_response(request)` would expose `read_some` through `std.io`. The streaming response owns its connection until consumed or closed. Reuse requires complete consumption and protocol permission.

The existing `std.cryptography` operation `sha256.hash_data(text)` manages result storage. The lower-level `std.cryptography.primitives.sha2` operation `sha256(dst, data)` uses the caller's buffer. Keep dependencies directed toward primitives so a shared utility need not pull in application or networking code.

### Formatting and output

`std.format` controls representation and `std.io` selects the destination. Pass text, raw values and formatted values to `print` or `println` in order. Strings are literal, including braces. Supply separators explicitly. This existing example prints `id=42 (0x2a)` followed by a newline for input 42.

```jvav
import std.io
import std.format.integer

fun print_id(id: int): bool = println("id=", id, " (0x", hex(id), ")")
```

Use `hexadecimal(id)` from `std.format` to retain a string. For direct output, `hex(id)` carries the radix. Use `println(output, "id=0x", hex(id))` to select a stream, file, socket or memory buffer.

**Proposal.** Compose width, padding, alignment, floating precision and time display as values. For example, `println("id=0x", pad_left(hex(id), width: 8, fill: '0'))` would print `id=0x0000002a` for 42. Only the digits receive padding. Logging can reuse these values without interpreting message text.

### Shared conventions

| Concern | Proposed convention |
| --- | --- |
| Imports | Use domain names such as `std.network` and `std.serialization`. Keep familiar abbreviations such as TCP, DNS and JSON. Import submodules independently and expose common operations from the domain entry point. |
| Functions and objects | Use functions for stateless algorithms and methods for handles, cursors, configuration and buffers. Share defaults, limits and error meanings across one-shot and reusable forms. |
| Lifetime | Return owning values by default. Document the owner and invalidation of `string_view` and `span`. Acquire required ownership before the first suspension. Avoid retaining temporary views. |
| Allocation | Distinguish owned strings from direct output such as `print(buffer, ...)`. Use `noalloc` only when guaranteed. |
| Failure | Use inferred enum exceptions at high levels and distinguish absence from failure. Preserve existing miss conventions such as `find`. At low levels keep byte counts, error codes and parse offsets. |
| Retry | Advance by completed bytes. Expose commit, flush and close failures. Specify whether a failed close leaves the handle open. Never silently replay completed writes. |
| Platform support | Keep values and algorithms portable. Isolate target-specific clocks, paths, processes, sockets and threads. Expose supported declarations per target and document limitations. |

### Time, text and system resources

| Module | Proposed operations and boundaries |
| --- | --- |
| `std.time` | Build `duration` with `seconds(5)` and `milliseconds(50)`. Use monotonic `instant.now()` for intervals and deadlines and UTC `timestamp.now()` for persistence and display. Keep them distinct. Retain `sleep(milliseconds: int)`. |
| `std.io.filesystem` | Compose lexical paths with `/` or `path.join`. Read UTF-8 text or raw bytes and enumerate entries through a path or an open directory handle. Filter entries with Jvav expressions. Recursive enumeration skips descent into child symbolic links. See the [filesystem guide](../../src/stdlib/README.md#filesystem). |
| `std.io.file` | Preserve mapped `file.open` and exclusive `file.create`. The filesystem module also provides explicit overwrite, append and single-rename `file.replace`. |
| `std.text` | Add a borrowed `split_view` with the same empty-field and separator rules as the existing owning `split`. |
| `std.format` | Extend integer formatters with composable display rules. Predicted UTF-8 bytes must equal bytes written. Specify display width units separately. |
| `std.concurrency.atomic`, `std.concurrency.sync`, `std.concurrency.thread` | Build synchronization on the [freestanding atomic operations](../../src/stdlib/README.md#atomic-operations). Use scope guards for mutexes and explicit `join()` for threads. Pass independently owned data until cross-thread retention and capture rules are settled. |

### Data exchange and asynchronous work

- **Current modules.** `std.concurrency.async` starts work at the call and supplies `awaitable<T>`. Import `std.concurrency.coroutine` separately for manual `coroutine<T>` and lazy `generator<T>` without an event loop.
- **Concurrency.** The [async library](../../src/stdlib/README.md#asynchronous-tasks) includes cooperative cancellation, timeouts, `when_any` and a bounded [`async_queue<T>`](../../src/stdlib/README.md#bounded-asynchronous-queues) with backpressure. Destructure it into a sender and a receiver. Releasing the last handle to either end closes that end. Use `_async` for counterparts returning `awaitable<T>`. Cancellation requests must not release active buffers before completion. Offer a thread pool separately from the single-threaded loop.
- **Networking.** Extend the blocking UDP and WebSocket APIs with deadlines. Share one monotonic deadline across HTTP resolution, connection and I/O. Report timeout and cancellation separately.
- **Structured data.** Provide `json.parse(text)`, `json.decode<T>(text)` and `json.encode(value)` in `std.serialization.json`. Define missing and explicit null fields before deriving mappings through reflection. Reject duplicate keys and numeric overflow by default. Detailed errors include byte offsets and field paths.
- **Text.** Use `std.text.unicode` for grapheme clusters and normalization. Keep strict transcoding as the default in `std.text.encoding` and allow explicit opt-in to replacement. Reuse compiled `std.text.regex` patterns and return half-open ranges in source code units.
- **Utilities.** Preserve the sequences of existing random engines as more distributions are added. Give `std.io.logging` explicit destinations and shared formatting rules.

### Specialized modules

| Module | Decisions to settle first |
| --- | --- |
| `std.intrinsic.simd`, `std.math.linear_algebra` | Vector width, element type, matrix layout and stride. Match scalar bounds and precision rules. |
| `std.math.bigint`, `std.math.decimal`, `std.math.complex` | Division and remainder signs, decimal precision and rounding, complex branches and special values. |
| `std.text.locale`, `std.serialization` | Pass locale explicitly. Keep machine formats stable. Establish field mapping with JSON before extracting common readers and writers. |
| `std.system.dynamic_library` | Add typed symbol lookup while retaining the lifetime of the current symbol handle. Preserve current export policy. |
| `std.testing.benchmark` | Import separately from `std.testing`. Record warm-up, iteration counts, clocks and sample distributions. Ordinary tests should not trigger measurement. |

**Suggested order.** Start with `duration` and `instant`. Use sleep, process waits and network timeouts to settle units, overflow and deadline rules. Then use one configuration file workflow to connect paths, text, formatting and JSON. Document supported targets, ownership, state after failure and a minimal call for each module. Group library tests by module under [test/stdlib/src](../../test/stdlib/src/).

## Implementation references

- Both [draft editions](CONTRIBUTING.md) share clause identifiers and library synopses. The [grammar](chapters/grammar.tex) lists productions.
- [Mamba feature cases](../../src/mamba/tests/features/) cover compilation, linking, execution and rejection of invalid programs.
- [Editor protocol cases](../../src/lsp/tests/features.py) cover diagnostics, completion, hover, signatures, definitions, references, renaming and document symbols.
