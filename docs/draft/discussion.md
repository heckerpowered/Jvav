# Jvav design notes

These notes record decisions, alternatives and open questions for J0001R1. Cite the [English draft](J0001R1.pdf) or the [Simplified Chinese draft](J0001R1-zh-CN.pdf) for language rules. Examples illustrate the design. Support depends on the target and compiler revision.

**Decision** marks an agreed choice. **Direction** records a goal whose details can change. **Open** marks a question. **Migration** identifies changes from earlier prototypes.

## Design principles

1. **Zero overhead.** Use the cost of expert hand-written C++ with equivalent semantics and safety as a baseline. Unused features should have no runtime cost. The basic cost model should hold with optimization disabled.
2. **Predictability.** Similar operations should follow consistent rules that readers can infer from declarations and uses.
3. **Low annotation burden.** Infer facts where possible. Ordinary code should need neither manual reference counting nor extra bindings solely to bind a reference to a temporary.

Define behavior and basic costs for separately compiled, unoptimized code first. Required static analysis can participate in type checking. Optional inlining, devirtualization or recovery of erased types cannot change program validity, overload resolution or results.

Programs express values, identity, lifetimes and permissions. The compiler can choose local storage for local lifetimes, transfer unique ownership and count references for dynamic sharing. These choices preserve aliasing, address validity and observable construction and destruction.

## Access paths and lifetimes

See [access and ownership](chapters/access.tex), [parameters and results](chapters/profile.tex) and issues O04, O06 and O09. Treat rebinding, write access, responsibility for destruction and the period of permitted access as separate questions.

**Decision.** `view` restricts writes and escape. A callee cannot retain the view in a global, longer-lived field or escaping closure. It can return a reference or view with a declared source. A visible `mut var` field remains writable through a runtime `val`, a `view` parameter or a pointer to a read-only structure. This exception changes neither visibility nor synchronization.

```jvav
struct counter(var value: int) {
    private mut var reads = 0

    view fun get(): int {
        reads++       // Allowed by mut var
        return value  // An ordinary var remains read-only here
    }
}
```

A view can observe writes through other paths. Mamba may pass a small value in a register or access a large structure in place if it preserves identity, writes through aliases, addresses, lifetimes and observable copy and destruction effects.

### Iteration bindings

**Decision.** Use the same explicit element bindings in `for`, `for await` and iteration callbacks such as `for_each`. An unqualified name or implicit `it` keeps its by-value semantics. Writing to a parameter in the body cannot silently grant write access.

| Binding | Access to the current element |
| --- | --- |
| `item` | Receive a value. A class value is a reference to the same object. |
| `ref item` | Bind a read-only reference to the element slot. |
| `mut ref item` | Obtain exclusive access to the slot, including permission to replace the element. |
| `move item` | Take ownership of the element, including a value with a deleted copy constructor. |

```jvav
for (move item in items) {
    destination.push_back(move item)
}

pending.for_each { move item -> destination.push_back(move item) }
for await (ref chunk in stream) { await output.write_async(chunk) }
pixels.as_parallel().for_each { mut ref pixel -> pixel.brightness *= 2 }
```

The binding requests an operation the source must support. A read-only span cannot supply mutable or consuming access. An element accessed by reference must remain valid through its last use, including across suspension. Concurrent writes require [disjoint writable ranges](#disjoint-writable-ranges).

The `move` binding transfers the current element into the iteration variable. The second `move` in `push_back(move item)` transfers it to the destination. If the body still owns the element on exit, normal cleanup destroys it exactly once. The source must never destroy an element it has already transferred.

### Sequential consuming iteration

**Decision.** Choose element ownership and container ownership independently. For a container that supports consuming iteration, `move item` removes one element as the binding takes ownership, before the loop body runs. Writing `move items` additionally transfers the container to the iterator.

```jvav
for (move item in items) {
    process(move item)
    if (finished()) break
}

for (move item in move pending) {
    process(move item)
    if (finished()) break
}
```

In the first loop the iterator has exclusive access to the container. After three iterations over A, B, C, D and E, a `break` leaves D and E in `items`, in order. A failure while processing C also leaves D and E. Completing the traversal leaves the container empty and reusable. Conflicting access through any alias is prohibited until cleanup restores the container.

In the second loop the source binding `pending` is consumed at entry. The iterator owns the remaining elements and destroys them on early exit, including exception unwinding. Require exclusive ownership of the container for this form. Moving a class reference alone does not establish uniqueness.

**Direction.** A [`vector`](../../src/stdlib/collections/vector.jvav) iterator can track the consumed prefix and compact the remaining suffix once during cleanup before relinquishing exclusive access. A complete traversal requires no compaction. An iterator that owns the container can destroy the remaining elements in place.

See [parallel consuming iteration](#parallel-consuming-iteration) for the effect of work already in flight on the remaining elements.

### Returning a reference

Ordinary functions, subscripts and dereference operators can return `ref T` or `mut ref T`. The result refers to storage supplied by an argument or receiver without gaining permissions. In this example `items` is nonempty. Indexing still checks the current count.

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

Reallocation can invalidate the reference to the element even while the container lives. Returning an independent integer avoids that dependency.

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

// Assume make_vector() is nonempty and first returns a reference to its first element.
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

Both grant read-only access. An ordinary structure parameter receives a copy or an explicitly moved value. An ordinary class parameter can retain the reference when permitted. A `view` accesses the original without requiring a copy. In the example, `consume` takes ownership at the last use of `data`.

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

A copied field retains the same target. A writable reference does not imply exclusive ownership. Both paths must preserve the validity of existing references and views.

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

**Direction.** Track origins per field through copying, moving and returning, using the same source contracts across modules. A result may refer to caller storage, but cannot outlive the local storage it refers to.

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

**Direction.** A container can offer `remove_first(list, key)` with write access limited to the call. Assume private links, references to structures and node destruction. Every non-null link points to a live node belonging to a single acyclic list. Only the container owns and updates nodes. Copying a pointer transfers no ownership (O04, O09).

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

Prevent shallow copies that would create a second owner, callbacks that can reenter and remove nodes, and safe access to removed nodes through stale addresses. Return a value or limit access by reference to a single call. Exposing unrestricted link mutation or destruction requires exposing the corresponding obligations.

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

Generic types are invariant by default. Initially only ordinary interfaces can specify covariance (`out`) and contravariance (`in`), subject to safe reference conversions. Function types permit contravariant parameters and covariant results. Overrides permit covariant results and require identical parameter types after substitution of the enclosing types’ template arguments.

Preserve parameter count, order and passing modes. Exclude slicing, numeric and user conversions. A `mut ref` target is invariant. Names can differ. Use the static receiver type for lookup, overload selection, named arguments and defaults. Overrides inherit defaults and cannot redeclare them. Dispatch selects the implementation.

An override preserves visibility, `pure`, `noexcept`, `view` and the inherited contracts, including the sources of returned references and views. It may weaken preconditions or strengthen postconditions. It cannot widen the exception set. A nonvirtual method cannot be hidden by an identical signature. Other overloads join the inherited set.

```jvav
class food {}
class meat : food() {}
class vegetable : food() {}

class animal {
    virtual fun eat(portion: meat) {}
    virtual fun eat(greens: vegetable) {}
}

class dog : animal() {
    override fun eat(item: meat) {}
}

val d = dog()
val a: animal = d
a.eat(portion: meat())
a.eat(greens: vegetable())
d.eat(item: meat())
```

The first and third calls select the override for meat. The second selects the inherited overload for vegetables. A method taking food would introduce a separate overload. An override can still satisfy several contracts with identical parameter types if it satisfies each independently.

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
ref c: point2d = p    // Refer to the base subobject of p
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

### Property requirements in concepts

**Decision.** A `val` requirement in a `concept interface` requires public read access to an instance member with the declared name and type. A read-only field, a writable field or a [computed property](chapters/storage.tex) can satisfy it. A restricted setter does not affect a public read. Apply the same exact type matching as for [method requirements](chapters/templates.tex).

```jvav
concept interface has_size {
    val size: usize
}

struct fixed_block(val size: usize) {}
struct resizable_block(var size: usize) {}
struct interval(val begin: usize, val end: usize) {
    val size: usize get() = end - begin
}

fun read_size<T: has_size>(value: T): usize = value.size
```

All three types satisfy `has_size`. Reading `interval.size` evaluates the getter on each access. The requirement alone guarantees neither assignment nor addressable storage. The existing [`sized` concept](../../src/stdlib/collections/vector.jvav) requires the method call `size()`, which is a separate operation.

**Decision.** A `var` requirement adds public write access to the corresponding `val` requirement. A public writable field or a computed property with a public getter and setter satisfies it. Both accessors use the exact declared type. A backing field is optional. A property with a public getter and `private set` satisfies only the `val` requirement.

For now, exclude extension properties from both checks. Importing an extension that supplies a missing getter or setter leaves the result of concept matching unchanged.

### Conditional members with `where`

**Decision.** Give `where` the role of a C++ requires-clause. An ordinary method of a class or struct template may constrain the enclosing template parameters even when the method introduces no template parameters of its own. Use the existing [constraint and overload rules](chapters/templates.tex) from `temp.constraints`.

After substituting the enclosing type arguments, exclude a method whose constraint is false from overload selection and structural matching. Leave its body uninstantiated. A satisfied method can fulfill a `concept interface` requirement through its public signature. Constraints on a method's own template parameters must still allow every argument the requirement permits.

For example, the proposed [stream capabilities](#stream-capabilities) let a buffered reader expose an exact byte count only when its source supplies one. The reader includes bytes it has already fetched but has yet to deliver.

```jvav
// Inside buffered_input<Input>, which already provides read_some.
fun remaining(): uint64 where Input is sized_input_stream {
    return source.remaining() + buffer.remaining()
}
```

With a sized file reader, the adapter satisfies `sized_input_stream`. With a TCP socket, it still satisfies `input_stream`, but the number of cached bytes alone cannot establish the remaining length.

Use `where requires { ... }` to select a declaration by checking expressions at compile time. A precondition such as `requires count > 0` applies to calls after overload selection.

### Object and runtime type information

Scalars, structures, classes, enums, arrays and functions can use `object` without explicit inheritance or an extra header. Structure copies retain value semantics and class references retain identity.

**Decision.** Like `std::any`, owning `object` requires a copy-constructible payload even for moves, in-place construction, assignment and container insertion. For a class this means copying its reference. The non-owning forms `view object`, `ref object` and `mut ref object` can refer to move-only values subject to ordinary permissions and lifetimes.

```jvav
// Assume file is move-only and inspect takes view object.
val handle = file("log.txt")
inspect(handle)                   // Temporary reference
val owned: object = move handle   // Error. file has no copy constructor.
```

**Trial representation.** Use two machine words. One points to shared type information for dispatch, copying, moving and destruction. The other stores an inline value, class reference or pointer to separate storage. This works with an open set of types. The cross-module ABI remains unsettled.

Concrete types retain their native layout. Direct access can use an address and descriptor without allocating or copying a payload. Inline storage depends on size, alignment and move semantics. Separate storage preserves value semantics and any dynamic allocation is subject to `noalloc`.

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

`object*` addresses object storage whose descriptor identifies the payload. `void*` carries only an untyped address. Both fit one pointer. An explicit cast in either direction preserves the address and descriptor without extracting the payload. Forming the pointer requires no unsafe context.

```jvav
var value: object = 42
val p: object* = &value
val raw = p as void*
val restored = raw as object*
unsafe { println((*restored) is int) }  // true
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

Check access at `get`, `set` or `invoke`. Explicit `unsafe` can bypass reflected visibility alone. Named access, typing, write permissions, initialized `val` fields, aliasing restrictions and lifetimes keep their usual rules. Reflected calls and construction resolve at compile time and preserve virtual dispatch.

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

A throwing constructor cleans up completed members and bases in reverse completion order. The incomplete object skips its own destructor. Synchronous destructors are implicitly `noexcept` and must handle any [escaping exceptions](chapters/exceptions.tex) internally. Final release through a base runs the full chain starting at the actual type without an explicit virtual destructor.

## RAII, copying, moving and shadowing

Write a destructor as `~T()` without repeating template arguments. Structures follow scope lifetime. Classes are destroyed on last release. Normal, early and exceptional exits all run cleanup. Execute the derived destructor body first, clean members in reverse completion order and destroy the base last.

Use a `view` source for copy construction and `move` for move construction. Contextual `= default` requests generation and `= delete` prohibits the operation. Moves are destructive and implicitly `noexcept`. The moved binding cannot be reused, reassigned or destroyed. The move is invalid if a later use of an existing reference conflicts with it.

**Implementation.** Mamba emits direct reverse cleanup for statically known completion order. When paths differ for fields with lifetime operations, it can record field indices after the last field. These contribute to `sizeof` while preserving field offsets. The external ABI remains open (O21).

### Implicit suspension during destruction

**Decision.** Allow destruction to suspend in an asynchronous context. Preserve the [order of destruction](chapters/access.tex) across suspension and resumption. If two local owners were initialized in the order `a`, then `b`, releasing `b` finishes before releasing `a` begins. Releasing a shared class reference triggers destruction only on the last release. A task publishes its result or exception after all cleanup required on that exit path has completed.

Keep [asynchronous calls](chapters/profile.tex) explicit about waiting for a result. The following example assumes that clearing `connections` may release the last reference to an object with an asynchronous destructor.

```jvav
val task = download(url)
connections.clear()
println("Cleared")
val data = await task
```

The call to `download` starts work and returns an `awaitable`. Clearing the vector may suspend the caller while destruction completes. The print follows completion of `clear()`, even if another task ran in the meantime. The download can finish before or after the print. Sequencing within one invocation gives no guarantee that shared state stays unchanged across a suspension.

**Direction.** Infer whether an operation can suspend for each generic instantiation. Include implicit releases during assignment, container operations and scope exit, including exception unwinding. Apply the same access and lock checks at explicit and implicit suspension points. Reject a potentially suspending operation while a guard that forbids suspension is live. A synchronous context requires a synchronous implementation. Keep synchronous instantiations free of coroutine machinery introduced solely for cleanup.

Use `nosuspend` as a proposed compile-time guarantee that an operation cannot suspend its caller. It gives no bound on blocking time. Expose potential implicit suspension points in the editor and consider `is_async_destructible<T>()` for reflection.

**Decision.** On a normal exit, an asynchronous destructor may propagate an exception. Include that possibility in the enclosing operation's inferred exception set even when the release is implicit. During unwinding, preserve the exception already in flight, including cancellation, and finish all remaining cleanup. A later cleanup failure cannot replace that exception.

**Open.** How does final release select a destructor when a type offers both synchronous and asynchronous cleanup?

### Cancellation during asynchronous destruction

**Decision.** Keep cancellation cooperative and pass [cancellation tokens](../../src/stdlib/concurrency/async.jvav) explicitly. When an operation exits with `async_error.cancelled`, run the same sequence of destructors as on any other exceptional exit. An asynchronous destructor can suspend and resume during cleanup. The task reports its outcome only after all required cleanup finishes.

Cleanup operations do not inherit the interrupted operation's token. Signalling that token before or during destruction cannot interrupt a cleanup operation unless the code explicitly uses it. A destructor can give an operation its own timeout or a separate cancellation token. This needs no special cancellation shield.

For example, the following proposed destructor treats a graceful shutdown failure as nonfatal. The five-second timeout belongs to shutdown, independently of the request that used the connection. The underlying handle still requires release.

```jvav
async ~connection() {
    try? await shutdown_async(timeout: 5.seconds)
}
```

Follow the [I/O cancellation rules](#io-timeouts-and-cancellation) before releasing storage. Keep the coroutine frame and resources accessed by reference alive until pending operations have stopped accessing them. A timeout can initiate cancellation, so safe cleanup may take longer than the timeout. Ending a wait with `wait_for` or `wait_until` alone leaves the original operation free to continue and cannot justify releasing its resources.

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

For named local owners prefer direct construction in the result slot, then automatic move, then a permitted copy. Parameters bound to the caller's storage cannot move automatically.

### Local shadowing

Resolve the initializer in the old scope before introducing a new local. The new binding may change type or mutability. Shadowing preserves destruction timing. Reuse storage only after its prior use ends and only if layout, addresses and existing references allow it.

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

Raw pointer reinterpretation uses `p as int*` or `p as? int*`. Checked conversion can reject misalignment and insufficient known extent. Success cannot establish a live target object or extend permissions or lifetime.

**Migration.** Replace C-style casts in sources and generated code. Horizontal spacing around a cast target no longer selects multiplication or conditional selection. Parenthesize the cast or test when a suffix could be read as an operator.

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

Pointers and references require real storage. A writable element reference allows `points[i].x = 42`. A structure returned by value requires explicit read, modification and writeback even with `[]=`. Whole-element assignment remains available. A simple integer read needs no intermediate reference.

## Data enumerations

Cases can name types. Match by case name or destructure with `val`. A successful branch gives its guard and body the narrowed receiver `this` and any destructured bindings.

Evaluate the subject once and try branches in order like `if / else if`. Matching introduces no extra copies, moves or reference bindings. `message.write -> println(it)` passes the payload like `if (msg is message.write) println(msg.it)`. A mutating guard invalidates contradictory narrowing facts.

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

### Strings as instructions

**Decision.** The standard library generally excludes APIs that interpret strings at run time as instructions for an operation. Use typed arguments to select behavior. The library will not provide format strings for input or output, including compile-time format strings. Jvav permits applications and third-party libraries to define their own format string syntax and implement it in ordinary code.

This policy allows parsing data such as numbers and JSON documents. For example, [scanning](#scanning-with-explicit-references) parses the input digits while the caller selects the radix with `hex(ref address)`. For [output](#formatting-and-output), `hex(address)` selects the radix and the surrounding text is literal.

### Choosing a package

Start with the domain of the data. Group frequently combined operations that follow the same rules. Put independent protocols, execution models and optional algorithm families in subpackages. Importing a parent leaves its children unimported.

| Domain | Current entry points | Planned extensions |
| --- | --- | --- |
| Text | `std.text`, `std.text.ascii`, `std.text.utf8` for scalar traversal and validation, `std.text.encoding` for binary conversions, `std.text.unicode` for normalization and grapheme clusters | `std.text.regex`, `std.text.locale` |
| Structured data | No general serialization interface yet | `std.serialization` for field mapping and `std.serialization.json` for JSON syntax and values |
| Mathematics | `std.math`, `std.math.bit`, `std.math.random`, `std.math.complex` | Big integers, decimals, complex transcendental functions and linear algebra |
| Collections | `std.collections` for containers and `std.collections.sequence` for lazy operations | Keep cross-container algorithms in `std.algorithm` |
| Concurrency | `std.concurrency.async`, `std.concurrency.coroutine`, `std.concurrency.atomic`, `std.concurrency.thread`, `std.concurrency.sync` | [Explicit schedulers and thread pools](#schedulers-and-thread-pools) |
| Time | [`std.time`](../../src/stdlib/README.md#time) for intervals, monotonic instants, Unix timestamps and stopwatches | [Calendar arithmetic and time zones](#calendar-arithmetic-and-time-zones) |
| Output | `std.format`, `std.format.integer`, `std.io`, [`std.io.compression`](../../src/stdlib/README.md#stream-adapters) for compressed streams and [`std.io.archive`](../../src/stdlib/README.md#zip-archives) for ZIP | [Building strings](#building-strings), [log prefixes](#log-prefixes) and [terminal I/O](#terminal-io) |
| Systems | `std.system`, its platform subpackages, `std.system.dynamic_library`, [`std.system.process`](../../src/stdlib/README.md#child-processes), [`std.system.signal`](../../src/stdlib/README.md#system-signals), `std.io.file` and `std.io.filesystem` | [Process environment](#process-environment) and typed dynamic library symbols |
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

fun load(client: http_client, target: url): config = try client.get_json<config>(target, timeout: 5.seconds)

async fun load_async(client: http_client, target: url, cancel: cancellation_token): awaitable<config> {
    return await client.get_json_async<config>(target, timeout: 5.seconds, cancel: cancel)
}
```

Use the [HTTP client](#http-client) to obtain a full response when the caller needs the status, headers or error body.

The existing `std.cryptography` operation `sha256.hash_data(text)` manages result storage. The lower-level `std.cryptography.primitives.sha2` operation `sha256(dst, data)` uses the caller's buffer. Keep dependencies directed toward primitives so a shared utility need not pull in application or networking code.

### URL construction

**Proposal for `std.network`.** Both `http(...)` and `https(...)` construct a `url`. The scheme supplies the default port. Pass a host name or an [IP address](#ip-addresses-and-endpoints) directly and use the named `port` argument for a different port. The host argument represents one component. Use `url.parse(input)` explicitly for a complete URL supplied as text.

```jvav
val api = https("api.example.com") / "api"
val user = api / "users" / 114
val local = http(ipv4.loopback, port: 8080) / "health"
val search = https("api.example.com", port: 8443) {
    path("api", "users")
    query("name", "Alice Smith")
    query("page", 1)
}
```

Each `/` appends one path segment and leaves the original URL usable. Each argument to `path(...)` contributes one segment under the same rules. Accept text and integer values. Encode each component independently from its UTF-8 bytes. For example, `api / "a/b"` ends in `/api/a%2Fb`. The search above ends in `/api/users?name=Alice%20Smith&page=1`. Repeated `query` calls append pairs in order, including repeated keys. Build the request target directly from these components without parsing the assembled URL again.

### HTTP client

**Proposal for `std.network`.** Use named arguments for optional settings, setters for later changes and receiver lambdas for headers, authentication and bodies. A request can override a client default for that call. Apply one [timeout and cancellation policy](#io-timeouts-and-cancellation) across name resolution, connection setup and transfer.

```jvav
val client = http_client(base_url: api, timeout: 10.seconds) {
    header("User-Agent", "MyApp")
}
val response = await client.get_async(user, timeout: 5.seconds) {
    header("Accept", "application/json")
    bearer_auth(token)
}
client.set_timeout(30.seconds)
client.set_base_url(https("other.example.com"))
```

Use the same client for synchronous calls and their `_async` counterparts. The table describes the result after a successful call or await.

| Operation | Result |
| --- | --- |
| `get(target)`, `post(target, body)`, `send(request)` | Full `http_response`, including redirects and HTTP errors |
| `get_string(target)`, `get_bytes(target)` | UTF-8 text or bytes after checking for a successful status |
| `get_json<T>(target)`, `get_json(target)` | A decoded `T` or a dynamic `json_value` after checking for success |

Accept a [JSON value](#json-values-and-output) directly as a request body or supply it through the request receiver. Set the JSON media type automatically.

```jvav
val users = https("api.example.com") / "users"
val created = await client.post_async(users) {
    bearer_auth(token)
    body(json.object {
        field("name", "Alice")
        field("age", 20)
    })
}
```

Keep `status_code` for every numeric code, including unknown ones. Offer `status` for matching known `http_status` values and `is_success`, `is_redirect`, `is_client_error` and `is_server_error` for classification. Inspect `headers` and `text()` even for a 404 response.

The client owns its connection pool and releases it through RAII. The proposed `client.open_response(request)` exposes streaming reads through `std.io`. The response holds its connection until consumed or closed. Reuse requires complete consumption and protocol permission.

**Implemented subset.** The [current implementation](../../src/stdlib/network/http.jvav) supports `https(host).get_string()`, `await http(host, port: 8080).get_async()` and the same operations on `url.parse(input)`. The original scheme-specific string calls remain available. Pass a JSON value directly to `post_async(data) { header("Accept", "application/json") }`. Each request opens a fresh connection. Async TCP, TLS and HTTP share the scheduler’s socket events. The system resolver still uses a worker. A client timeout limits the asynchronous wait and leaves the request in progress. Relative paths against `base_url`, transport cancellation, pooling and streaming bodies remain open. HTTPS never falls back to plaintext.

### HTTP route parameters

**Implemented subset.** [HTTP and HTTPS listeners](../../src/stdlib/network/README.md#serving-http-and-https) accept a shared `http_router` or a registration lambda. Literal paths, `http_context` receivers, buffered bodies and asynchronous handlers work with both transports. Typed path captures below remain a language design proposal.

**Direction.** Register a handler with an `http_context` receiver. Interleave literal path fragments with [output declarations](#output-declarations-in-calls). Each declaration consumes one complete path segment. A manipulator selects its conversion. Literal fragments have no placeholder syntax.

```jvav
get("/users/", val uid: int, "/posts/", val pid: int) {
    json(find_post(uid, pid))
}

get("/objects/", hex(val id: uint64)) {
    json(find_object(id))
}
```

Registration records the matching rules. Each successful match supplies fresh bindings to one handler invocation. For example, a request for `/objects/2a` supplies `id == 42`. Concurrent requests never share output storage. Bindings used after suspension live with that invocation. A failed match exposes no bindings and does not invoke the handler.

### Stream capabilities

**Decision.** Model stream capabilities as independent `concept interface` constraints in `std.io`. Standard library types should list the concepts they support in their base lists so readers can see their intended use. For example, a file reader with an exact remaining length declares `: sized_input_stream`. A TCP socket declares `: input_stream, output_stream` for synchronous I/O.

Keep [structural matching](chapters/templates.tex) available. A third-party type with matching public instance methods satisfies the same compile-time constraints without declaring the concepts. An explicit declaration asks the compiler to check the implementation at type declaration or template instantiation. It requires no runtime interface dispatch.

```jvav
concept interface input_stream {
    fun read_some(dst: span<byte>): io_result
}

concept interface output_stream {
    fun write_some(src: span<view byte>): io_result
}

concept interface sized_input_stream : input_stream {
    fun remaining(): uint64
}
```

Use the existing [partial transfer contracts](../../src/stdlib/io/transfer.jvav) for `read_some` and `write_some`. The following capabilities can be combined as needed.

| Concept | Capability |
| --- | --- |
| `sized_input_stream` | Report the exact number of unread bytes from the current logical position for [bounded transfers](#transfer-lengths). |
| `seekable_stream` | Reposition the stream cursor. |
| `flushable_stream` | Flush pending output and report failures. |
| `async_input_stream` | Read asynchronously into a caller-provided destination. |
| `async_output_stream` | Write asynchronously from a caller-provided source. |

Constrain each operation only by the capabilities it uses. Keep `scan`, `print`, `println` and `transmit` as free functions available through UFCS. A stream can support these operations without defining forwarding methods.

### Tied input

**Decision.** Keep streams untied by default. `tie(input, output)` and `input.tie(output)` return an input adapter. Only the adapter stores the binding. Creating it leaves both streams' configuration unchanged and adds no binding field or runtime check to ordinary reads.

```jvav
val input = stdin().tie(stdout())
var age = 0
if (print("Age? ") && input.try_scan(age)) {
    println(age)
}
```

Reuse the source's read position and buffer. Flush the associated output just before a read needs to fetch data from the device, including a direct read that bypasses an empty buffer. A zero-length request, a cache hit or a deferred input error requires no flush. If flushing fails, report the error before reading from the device.

To read without the binding, use the same original reader. For example, after `val input = buffered(socket)` and `val interactive = input.tie(output)`, continue with `input` to preserve any unread bytes. Reading directly from `socket` could skip those bytes.

### Stream I/O and write progress

**Proposal.** Offer synchronous and asynchronous operations on the same stream. Use the `_async` suffix for the asynchronous form. Keep the existing [byte transfer operations](../../src/stdlib/io/transfer.jvav) and `io_result` for device implementations and callers that need both a byte count and an error code.

| Synchronous | Asynchronous | Successful completion |
| --- | --- | --- |
| `read(dst)` | `read_async(dst)` | Return a `usize` byte count. A short read is valid. Zero for a nonempty destination means end of input. |
| `write(src)` | `write_async(src)` | Return `void` once the stream has accepted all bytes. |
| `write(cursor)` | `write_async(cursor)` | Write the remaining bytes and advance the cursor. Return `void` on success. |

The asynchronous forms return `awaitable<usize>` for reads and `awaitable<void>` for writes. Both forms throw on failure. Use a plain source for ordinary writes. Use a cursor when recovery depends on how much the stream accepted.

```jvav
await stream.write_async(header)
var cursor = write_cursor(data)
try {
    await stream.write_async(cursor)
} catch {
    println("Bytes accepted: ", cursor.position)
    println("Bytes remaining: ", cursor.remaining)
}
```

`write_cursor(data)` holds a read-only view of the source without copying its bytes. Its byte position starts at zero. Advance it by each confirmed transfer, including a prefix reported together with an error. After failure or cancellation, `remaining` counts the bytes beyond that position. Passing the cursor again starts at that position. Only resume when the device and protocol allow it. Acceptance by a stream does not guarantee delivery to a peer or persistence on disk.

An asynchronous read requires exclusive access to its destination. A write requires shared read access to its source and exclusive access to its cursor, if supplied. Keep the referenced local variables alive at stable addresses in the coroutine frame while I/O can still access them. Reject conflicting access and operations that would use a reference or view after it expires. Dropping a handle or requesting cancellation cannot end the access restrictions early. Defer destruction of the referenced objects and reclamation of the frame as needed without blocking the scheduler thread.

### Transfer lengths

**Decision.** Name the requested extent of a read or transfer explicitly. Append `_async` to the full operation name. Counts are in bytes and start at the current read position.

| Synchronous | Asynchronous | Behavior |
| --- | --- | --- |
| `input.read(dst)` | `input.read_async(dst)` | Allow a short read. |
| `input.read_exactly(dst)` | `input.read_exactly_async(dst)` | Fill the destination or report truncation on early EOF. |
| `input.read_at_least(dst, n)` | `input.read_at_least_async(dst, n)` | Read at least `n` bytes, up to the destination capacity. Report truncation if EOF arrives before `n` bytes. |
| `input.read_to_end()` | `input.read_to_end_async()` | Collect all remaining bytes until the input ends. |
| `output.transmit(input)` | `output.transmit_async(input)` | Require a sized input and copy exactly its initial `remaining()` byte count. |
| `output.transmit_at_most(input, n)` | `output.transmit_at_most_async(input, n)` | Stop after `n` bytes or at normal EOF, whichever comes first. |
| `output.transmit_exactly(input, n)` | `output.transmit_exactly_async(input, n)` | Copy exactly `n` bytes or report truncation on early EOF. |
| `output.transmit_to_end(input)` | `output.transmit_to_end_async(input)` | Copy until the input ends, even when its length is unknown. |

Neither counted transfer consumes bytes past its requested count. The `_to_end` operations follow the input's own end condition. For example, `await output.transmit_to_end_async(response.body)` stops when the HTTP body ends, even if the connection stays open. Propagate a body decoding error or premature termination as a failure.

These dot calls use the destination-first free functions through UFCS. Transferring bytes adds no framing. A protocol that needs a byte count on the wire can explicitly request a [length prefix](#variable-length-integers-and-length-prefixes).

**Migration.** The [current generic transfer functions](../../src/stdlib/io/transfer.jvav) use `transmit(output, input)` for copying until EOF and `transmit_all(output, input, count)` for exact transfers. Migrate callers that rely on EOF to `transmit_to_end` and exact transfers to `transmit_exactly` before changing the two-argument operation.

### Scanning with explicit references

**Proposal.** Share the [integer manipulator names](../../src/stdlib/format/print.jvav) `bin`, `oct`, `dec` and `hex` between input and output. The argument selects the overload. `hex(value)` captures a value for output, including a literal or expression. `hex(ref value)` refers to a writable integer through a `mut ref` parameter and selects base 16 for input. The destination type determines the valid range.

```jvav
var address = 0
var length = 0
if (try_scan(input, hex(ref address), length)) {
    println(output, hex(address), " ", length)
}
```

With input `2a 16`, the variables receive 42 and 16. A plain integer destination still requests decimal input, so `length` and `dec(ref length)` have the same effect here.

Allow [`scan`, `try_scan` and `scan_checked`](../../src/stdlib/io/scan.jvav) to mix ordinary writable variables with temporary input manipulators. The referenced destination must remain writable and alive throughout the scan. Reject `hex(value)` as an input destination. Preserve left-to-right assignment and existing error reporting. On failure, earlier assignments stand and the failed field and later destinations keep their previous values.

### Output declarations in calls

**Decision.** Allow `val name: T` and `var name: T` in output positions, including inside input manipulators. The former creates an immutable binding and the latter permits reassignment after initialization. Neither requires a default value or a separate `out` keyword. Keep `hex(ref address)` for an existing writable destination.

```jvav
scan(input, hex(val address: uint64), var length: int)
println(hex(address), " ", length)
```

An output declaration is readable only where every incoming control-flow path guarantees successful initialization. The call above throws on failure, so the next statement can use both names. For conditional input, `if (!try_scan(input, val n: int)) return` makes `n` available after the guard. On failure or exception, destroy any newly initialized outputs that go out of scope. Earlier writes to existing destinations retain the usual scan semantics.

**Direction.** Use a compiler-checked contract that user-defined functions and manipulators can also express. A manipulator forwards the destination and selects a conversion. Constructing it alone gives no initialization guarantee. The consuming operation specifies when its outputs are ready, for example normal return from `scan` or `true` from `try_scan`. Use existing variables with `scan_checked` to inspect its status. An ordinary writable reference alone gives no such guarantee.

**Open.** How should a declaration express a success condition or a guarantee that applies only inside a callback?

### Serialization defaults and annotations

**Proposal for `std.serialization`.** Derive the mapping of ordinary public records from compile-time reflection. An unannotated record works with both `json.encode(value)` and `binary.encode(value)` when each format supports its fields. Callers do not need to repeat the field list in a separate schema or write a serializer.

Specify only the differences from the defaults. At most one configuration annotation per format may appear on each declaration. Group related options as named arguments. A record sets defaults for its fields. A field overrides only the options it specifies, and each codec ignores annotations belonging to other formats.

```jvav
[binary(endian: endian.big)]
struct user(
    val id: uint32,
    [json(name: "username", omit_empty: true)]
    [binary(max_length: 64)]
    val name: string = ""
)
```

JSON uses `username` when reading and writing this field. Encoding skips an empty name, and decoding a missing name uses the constructor default. Binary encoding keeps the field in declaration order even when its value is empty. The binary length limit applies only to that format.

Use a shared annotation only when all participating codecs agree on its meaning. For example, `[transient]` would exclude a field from both encoding and decoding. The constructor must still be able to initialize it. A shared `[max_length(...)]` requires agreement on the unit being counted. Annotation names remain provisional.

### Decoding limits

**Decision.** Share `decode_limits` in `std.serialization` across binary and JSON decoding. Apply finite defaults even when the caller omits `limits`. Each top-level operation starts with a fresh budget. Nested values share the remaining input bytes and element count. Track depth along the current path, with a default maximum of 64.

```jvav
val limits = decode_limits(max_bytes: 1048576, max_elements: 100000, max_depth: 32)
val from_stream = binary.read<user>(input, limits: limits)
val from_text = json.decode<user>(text, limits: limits)
```

These calls use the same settings with independent budgets. A field's `[binary(max_length: 64)]` constrains both encoding and decoding to 64 UTF-8 bytes for a string or 64 elements for a dynamic array. Raising a decoding budget cannot relax a field constraint.

Reject invalid lengths, arithmetic overflow and exceeded limits before allocating for a declared count. If the remaining input size is known, reject a count that cannot fit even the minimum encoded size. Count elements even when their encoding occupies zero bytes.

Cap initial preallocation based on an unverified length at 1 MiB. Grow as data arrives, subject to the remaining budget. A decoder with contiguous input may allocate the final capacity once when it can establish that the full payload is present and fits the limits.

**Open.** Choose the default values for `max_bytes` and `max_elements`. The example shows caller-selected limits.

### Framed message failures

**Decision.** A framing or decoding failure ends the network session by default. Knowing where the next frame starts cannot establish that both peers still agree on the session state. For example, if a reader skips a malformed document selection, the next edit could affect the previously selected document.

Restrict the decoder to the current frame. A short transport read can leave a length prefix or payload incomplete. Continue assembling the same frame while more input can arrive. End of input partway through a frame means truncation.

Deliver a message only after decoding the entire payload and checking the [decoding limits](#decoding-limits). An invalid length, a truncated frame, a limit violation, a malformed value or unexpected trailing bytes all fail the read. Leave any caller-provided destination unchanged.

Before reporting the error, mark the session's frame reader permanently failed and stop dispatching messages. The session owner discards pending input and closes the session. Catching the error cannot resume reading. Do not scan for another frame, skip the failed message or reset the reader.

The application protocol decides how to handle a business rule violation after a message has decoded successfully. Decoding an independent buffer reports failure to its caller without closing unrelated resources.

#### End of input between messages

**Decision.** Use `read<T>()` or `read_async<T>()` when the caller requires one message. Use `messages<T>()` with `for` or `for await` to read until the stream ends.

| End of input | Single read | Message iteration |
| --- | --- | --- |
| Before the first byte of the next frame | Throw `end_of_stream` | End the loop normally |
| During a length prefix or before the declared payload is complete | Throw `truncated_frame` | Throw `truncated_frame` |

Deliver any complete buffered messages before reporting end of input. A truncated frame follows the session failure rules above, including when an earlier call received part of the frame before a timeout or cancellation.

```jvav
val reader = frame_reader(socket)
for await (request in reader.messages<request>()) {
    await handle(request)
}
```

#### Resuming a frame after timeout or cancellation

**Decision.** If a read times out or the caller cancels it while the transport remains usable, the frame reader keeps all confirmed progress. Follow the [I/O cancellation rules](#io-timeouts-and-cancellation) before reporting the interruption. Account for bytes received during cancellation and leave the caller's destination unchanged.

Resume on the same reader with the same message type and codec. Keep the partial length prefix or payload, decoder state and remaining [decoding budget](#decoding-limits) in the reader. A new call may supply a fresh timeout and cancellation token. For example, after receiving 800 bytes of a 1024-byte payload, the reader needs only the remaining 224 bytes. Deliver the completed message once.

Enforce a separate monotonic deadline for the entire frame. Time spent paused counts toward this deadline. Neither progress nor a new call extends it. When the deadline expires, terminate the session and release the pending frame once outstanding I/O has stopped. A known framing or decoding failure remains terminal even if cancellation arrives at the same time.

**Open.** Choose the default frame duration and whether the deadline starts at the first read request or the first byte of the length prefix.

### Binary serialization

**Proposal for `std.serialization.binary`.** Use one encoding for memory, streams and [I/O manipulators](#scanning-with-explicit-references). Use compile-time reflection to visit public instance fields in declaration order, recurse into nested records and encode fixed arrays in element order. Omit native padding. Reject pointer and reference fields at compile time. Follow the [record reader](../../src/stdlib/serialization/record.jvav) approach for immutable records. Decode the required fields before invoking the constructor. Truncated input fails even when the constructor declares defaults.

Use `binary.encode(value)` and `binary.decode<T>(bytes)` for memory, `binary.write` and `binary.read<T>` for streams, and `write_async` and `read_async<T>` for their asynchronous counterparts. For fixed-size encodings, support compile-time `binary.size_of<T>()` and heap-free `binary.encode_into(storage, value)` with caller-provided storage on freestanding targets.

#### Byte order

Start with little-endian on every host. A named `endian` argument or a `big_endian(...)` or `little_endian(...)` wrapper supplies the initial byte order for the operation. For scanning into an existing variable, pass `ref` inside the wrapper.

```jvav
struct packet_header(val version: uint8, val kind: uint16, val length: uint32)

val header = packet_header(1, 2, 1024)
constexpr val size = binary.size_of<packet_header>()
binary.write(output, header, endian: endian.big)
val received = binary.read<packet_header>(input, endian: endian.big)
```

The encoded size is seven bytes. The big-endian representation is `01 00 02 00 00 04 00`. Writing `print(output, big_endian(header))` produces the same bytes without a newline.

Follow [binrw's byte order rules](https://docs.rs/binrw/0.15.2/binrw/docs/attribute/index.html#byte-order) for both reading and writing. Within each value, use the first applicable setting in this order.

1. The field annotation.
2. The enum case annotation.
3. The struct or enum annotation.
4. The byte order inherited from the enclosing field or supplied by the caller at the top level.

When a field contains a nested value, pass the field's byte order to that value and apply the same rules again. A nested type with its own byte order therefore keeps it even when the enclosing field specifies a different order.

```jvav
[binary(endian: endian.big)]
struct mixed_header(val version: uint8, val kind: uint16, [binary(endian: endian.little)] val length: uint32)

struct packet([binary(endian: endian.little)] val header: mixed_header, val id: uint16)

val bytes = binary.encode(packet(mixed_header(1, 2, 1024), 3), endian: endian.big)
```

The result is `01 00 02 00 04 00 00 00 03`. The `mixed_header` annotation selects big-endian for `kind` despite the little-endian setting on `packet.header`. The `length` field selects little-endian for itself. The sibling field `id` inherits big-endian from the call.

#### Variable-length integers and length prefixes

Ordinary integer fields keep their fixed width. Use `varint(value)` for variable-length output and `varint(ref value)` for input. The integer type selects the encoding in both directions. Unsigned integers use ULEB128. Signed integers use ZigZag followed by ULEB128, so a signed value of −1 encodes as `01` and a signed value of 1 as `02`. Byte order settings do not affect these encodings.

By default, prefix a string with its UTF-8 byte count and a dynamic array with its element count. Encode both counts as unsigned integers using `varint`. For example, the string `"猫"` encodes as `03 E7 8C AB`, and an empty string encodes as `00`. Fixed arrays have no length prefix. Reserve `binary.size_of<T>()` for types whose encoded size is independent of the value.

Use `binary.size_of(value)` to query the encoded byte count of a particular value. Reuse known lengths where possible. Computing the size of a collection of variable-length elements may require visiting each element.

Ordinary records have no outer length prefix. Use `length_prefixed(binary(value))` when the protocol requires the encoded payload size before the record. Apply the [decoding limits](#decoding-limits) to each length prefix before reserving storage.

### Iterating over lines and byte chunks

**Proposal for `std.io`.** Use `lines(input)` for UTF-8 text and `chunks(input, size)` for binary data. Both adapters read on demand. Use `for` with a synchronous input and [`for await`](../../src/stdlib/README.md#asynchronous-iteration) with an asynchronous input. The loop selects the iteration protocol.

```jvav
for (line in lines(input)) {
    println(line)
}

for await (chunk in chunks(response.body, 65536)) {
    await output.write_async(chunk)
}
```

`lines` yields a `string_view` for each line. Follow [`read_line`](../../src/stdlib/io/scan.jvav) for line endings. Strip LF or CRLF, preserve empty lines and yield a final unterminated line. A trailing newline adds no extra line. Read contiguous lines directly from the input buffer and use reusable scratch storage when a line spans buffers.

`chunks` yields a `span<view byte>` containing between one and `size` bytes. Require a positive size. As with [`read_some`](../../src/stdlib/io/transfer.jvav), a short read is valid. Yield the available bytes without waiting to fill the chunk. End of input produces no empty chunk. Propagate read failures separately from end of input.

Each view refers to storage valid for the current iteration. The iterator keeps that storage stable across an `await` in the loop body and may reuse it when the loop advances. Reject uses that outlive the iteration, including pending operations that could still access the view. To keep an element, explicitly copy it with `string(line)` or `copy_of(chunk)`. Leaving the loop keeps the underlying input open.

### I/O timeouts and cancellation

**Proposal.** Asynchronous I/O accepts two optional named arguments, `timeout` (a `duration`) and `cancel` (a `cancellation_token`). Callers can supply either or both. Convert the timeout to a monotonic deadline once at the start of the operation. A partial transfer or internal retry uses the remaining budget.

```jvav
val deadline = instant.now() + 5.seconds
await socket.write_async(request, timeout: deadline.remaining(), cancel: token)
val count = await socket.read_async(response, timeout: deadline.remaining(), cancel: token)
```

Use [`instant.remaining()`](../../src/stdlib/time/instant.jvav) to share a budget across calls. The first version omits a separate `deadline` parameter on I/O operations.

When the timeout expires or the token signals cancellation, request cancellation of the underlying operation. Report `async_error.timeout` or `async_error.cancelled`, respectively, only after the device has stopped accessing the buffer, the cursor reflects confirmed progress and the operation no longer accesses the buffers. Cleanup can therefore take longer than the timeout.

The existing [`wait_for` and `wait_until`](../../src/stdlib/concurrency/async.jvav) limit only the wait. If the wait times out or is cancelled, the original operation can still be pending. Its access restrictions remain in force until it completes. Keep the original handle to await it again before inspecting the cursor or reusing the destination.

### IP addresses and endpoints

**Proposal.** Construct addresses from numbers in source code. Use `ipv4` with four octets or `ipv6` with eight 16-bit groups, in written order. Both produce an [`ip_address`](../../src/stdlib/network/resolver.jvav). Reject out-of-range components without truncation. Pair an address with a numeric port using `ip_endpoint`.

```jvav
val local = ipv4(127, 0, 0, 1)
val remote = ipv6(0x2001, 0xdb8, 0, 0, 0, 0, 0, 1)
val destination = ip_endpoint(remote, 8080)
```

Use the same address and endpoint values for TCP, UDP and DNS results. Pass the binary address directly to the transport. Keep the port separate from the address so IPv6 requires no brackets in source code.

For external text, call `ip_address.parse(text)` explicitly. It accepts numeric IPv4 or IPv6 addresses only and never performs DNS lookup. Use `host_name("example.com")` to request name resolution when connecting. Avoid a string overload that guesses whether the input is a numeric address, a hostname or an endpoint.

### TCP connections and listeners

**Proposal for `std.network.tcp`.** Use `tcp.connect(host, port)` or `tcp.connect_async(host, port)` for outgoing connections. Accept a typed hostname or IP address with a port, or a single [IP endpoint](#ip-addresses-and-endpoints). Use `tcp.listen(address, port)` to bind a listener and `accept()` or `accept_async()` to receive one connection. Connections support the same [stream operations](#stream-io-and-write-progress) regardless of which side opened them.

```jvav
val socket = await tcp.connect_async(destination, timeout: 5.seconds)
await socket.write_async(request)
val count = await socket.read_async(response)
```

A listener also supports [asynchronous iteration](../../src/stdlib/README.md#asynchronous-iteration). Each iteration accepts one connection. The example handles one connection at a time. The loop does not start a background task for each client.

```jvav
val listener = tcp.listen(ipv4(127, 0, 0, 1), 8080)
for await (client in listener) {
    await handle_client(client)
}
```

Connections and listeners release their resources automatically when the last reference goes away. Retain `close()` for explicit shutdown. Closing a listener leaves previously accepted connections usable. Pending operations follow the [I/O cancellation and buffer access rules](#io-timeouts-and-cancellation).

**Open questions.** Should the existing [`tcp_socket`](../../src/stdlib/network/tcp.jvav) serve directly as the stream? Which local addresses should the shorthand `tcp.listen(port)` bind?

### Formatting and output

`std.format` controls representation and `std.io` selects the destination. Pass text, raw values and formatted values to `print` or `println` in order. Strings are literal, including braces. Supply separators explicitly. This existing example prints `id=42 (0x2a)` followed by a newline for input 42.

```jvav
import std.io
import std.format.integer

fun print_id(id: int): bool = println("id=", id, " (0x", hex(id), ")")
```

Use `hexadecimal(id)` from `std.format` to retain a string. For direct output, `hex(id)` carries the radix. Use `println(output, "id=0x", hex(id))` to select a stream, file, socket or memory buffer.

**Proposal.** Compose width, padding, alignment, floating precision and time display as values. For example, `println("id=0x", pad_left(hex(id), width: 8, fill: '0'))` would print `id=0x0000002a` for 42. Only the digits receive padding. Logging can reuse these values without interpreting message text.

### Numeric text

**Proposal.** Share numeric representations across `print`, `println`, `format` and text encoders that accept numeric manipulators. Integers use decimal by default. Select other bases explicitly with `bin`, `oct` or `hex`. A binary codec follows its [binary encoding rules](#binary-serialization).

For a nonzero finite floating-point value, use the shortest decimal significand that reads back to the same value in the original type. Let `e` be the exponent of the resulting decimal in normalized scientific notation. Use plain notation for `-4 ≤ e < 16`, retaining `.0` on whole numbers. Otherwise use scientific notation with a lowercase `e`, an explicit exponent sign and at least two exponent digits. Preserve the sign of zero as `0.0` or `-0.0`. A floating-point destination in [`scan`](#scanning-with-explicit-references) accepts both forms by default.

Use `fixed(x)` or `scientific(x)` to force a notation. An optional second argument specifies the number of digits after the decimal point, as in `fixed(x, 2)` or `scientific(x, 3)`. Use `hexfloat(x)` for hexadecimal floating-point output.

### Building strings

**Proposal.** Use `format(items...)` to return the text that `print(items...)` would emit. The result is an owning `string`. Braces are literal and a newline must be requested explicitly. Use `string_buffer` for repeated writes and `build_string` for a receiver closure that returns the completed string. Defer separate `sprint` and `sprintln` entry points.

```jvav
val label = format("id=0x", hex(id))
val buffer = string_buffer()
println(buffer, label)
println(buffer, "count=", count)
val report = buffer.take()

val summary = build_string {
    this.println("id=0x", hex(id))
    this.println("count=", count)
}
```

The buffer has no internal lock. Synchronize shared access externally. Existing shared streams retain their synchronization. Use `reserve` to request capacity, `clear` to reuse storage, `view` to access the current text without copying it until mutation, and `to_string` for an independent snapshot. `take` returns the contents and resets the buffer, transferring storage when possible.

For known output sizes, check the total UTF-8 byte count for overflow, allocate the final string once and write directly into it without growth. Fold constant output when possible. Fuse consecutive writes when this preserves evaluation order, errors, side effects, access restrictions and observable buffer state. Sizing must never evaluate a user expression twice. For unknown sizes, allow segmented storage and a final copy into contiguous text. A fixed-capacity `byte_buffer` remains available when the output must fit a specified allocation.

### Log prefixes

**Proposal for `std.io.logging`.** Treat each log level as an output destination. Use `println(log.info, "id=0x", hex(id))` with the default logger or supply a stream, file or string buffer to a named logger. Customize the prefix with a trailing receiver closure.

```jvav
val network = logger(name: "network", output: stderr(), level: log_level.info) {
    this.print("[", level, "] [", name, "] ")
}
println(network.info, "Listening on port ", 8080)
// [INFO] [network] Listening on port 8080
```

The receiver exposes the record's level, logger name and timestamp. Its `print` appends to the current record. Use `this.print` to disambiguate it from the imported `std.io.print`. The receiver is valid only during the callback. A logger should read the clock only if the prefix needs a timestamp.

Apply the level filter before invoking the prefix. Ordinary call arguments still follow normal evaluation rules. Invoke the closure once per accepted record, then write the original items and the line feed requested by `println`. By default, embedded line breaks do not repeat the prefix. Keep prefix and body together under the destination's existing synchronization, without acquiring its lock again inside the callback. A private `string_buffer` requires no lock.

### Terminal I/O

**Proposal for `std.io.terminal`.** Use extension properties to style individual values in `print` and `println`. Styles compose with existing formatters and apply only to the wrapped value.

```jvav
import std.io
import std.io.terminal
import std.format.integer

println("Error: ".red.bold, message)
println("Address: 0x", hex(address).cyan)
println("Warning".rgb(255, 128, 0))
```

Select standard, 256-color or RGB output according to the final destination's capabilities. Check standard output and standard error independently, including when a logger wraps either stream. By default, files, string buffers and redirected streams receive plain text. Preserve the styling of surrounding text when a styled value ends.

The first stage includes terminal detection, dimensions, cursor movement and visibility, screen clearing, alternate screens and keyboard input with optional echo. Use scoped guards to restore changes to input mode, screen and cursor visibility in reverse order on normal exit and exception unwinding.

Reserve `std.io.terminal.event` for keyboard, mouse and resize events, including asynchronous iteration. Defer decisions about `std.io.terminal.widgets`, including progress bars and tables.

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
| `std.text` | Add a non-owning `split_view` with the same empty-field and separator rules as the existing owning `split`. |
| `std.format` | Extend integer formatters with composable display rules. Predicted UTF-8 bytes must equal bytes written. Specify display width units separately. |
| `std.concurrency.atomic`, `std.concurrency.sync`, `std.concurrency.thread` | Build synchronization on the [freestanding atomic operations](../../src/stdlib/README.md#atomic-operations). Use scope guards for mutexes and explicit `join()` for threads. Check [cross-thread transfers and captures](#cross-thread-transfers-and-captures) at compile time. |

### Linear allocators

**Proposal.** Use `linear_allocator` for growable storage and `fixed_linear_allocator` for a caller-supplied buffer. Both allocate successive aligned regions and reclaim storage in bulk.

```jvav
val scratch = linear_allocator(capacity: 4096)
var storage: byte[4096] = {}
val fixed = fixed_linear_allocator(storage)
```

The initial capacity of `scratch` is measured in bytes. It may acquire additional blocks while keeping existing allocations in place. The size of `storage` is a hard limit for `fixed`, including alignment padding. It never falls back to the heap. Keep the buffer alive until all uses of the allocator and its allocations have ended.

Keep the existing `vector<T, A>` interface. Whether allocator choice should affect container type identity remains a separate question.

### Process environment

**Proposal.** Import `std.system` and use `environment` as the single entry point for the current process, its environment and host information.

```jvav
import std.system
import std.io.filesystem

val mode = environment.get("MODE") ?: "production"
val config = environment.home_directory / ".jvav" / "config.json"
```

| Members of `environment` | Contract |
| --- | --- |
| `get(name)`, `set(name, value)`, `remove(name)` | Read or update the current process environment. `get` returns `string?`. A missing variable yields `null`, while a present empty value yields `""`. |
| `current_directory`, `home_directory`, `temp_directory`, `executable_path`, `application_data_directory` | Return [filesystem paths](../../src/stdlib/README.md#filesystem) that compose with `/`. |
| `os`, `architecture` | Use enums for both, as in `environment.os == operating_system.windows`. |
| `os_version`, `processor_count`, `machine_name`, `user_name` | Expose system and user information. |
| `process_id`, `arguments`, `exit_code` | Preserve the existing [command-line convention](../../src/stdlib/README.md#command-line-arguments) for arguments. Index zero is the first argument after the executable name. |

Use `command.env(name, value)` to configure a child process without modifying the parent's environment.

### Calendar arithmetic and time zones

**Proposal.** Represent a calendar date with `calendar_date`, a time of day with `clock_time` and their combination without a time zone with `date_time`. A fixed `utc_offset` gives an `offset_date_time`. A regional `time_zone` supplies the rules for a `zoned_date_time`. Keep `timestamp` for the Unix timeline and `instant` for monotonic deadlines.

Offer integer extension properties and matching functions for both kinds of arithmetic. Support compile-time construction without heap allocation.

| Extension | Function | Result | Meaning |
| --- | --- | --- | --- |
| `1.days` | `days(1)` | `duration` | Exactly 24 hours |
| `1.weeks` | `weeks(1)` | `duration` | Exactly 168 hours |
| `1.calendar_days` | `calendar_days(1)` | `calendar_period` | One calendar day |
| `1.calendar_weeks` | `calendar_weeks(1)` | `calendar_period` | Seven calendar days |
| `1.months` | `months(1)` | `calendar_period` | One calendar month |
| `1.years` | `years(1)` | `calendar_period` | One calendar year |

For a `zoned_date_time` named `meeting`, `meeting + 1.weeks` advances by 604800 seconds. Use `meeting + 1.calendar_weeks` to request the same local clock reading seven dates later. A change in UTC offset can make the two results differ. The rules for skipped or repeated local times and month-end arithmetic remain open.

### Schedulers and thread pools

**Proposal.** Use `awaitable<T>` for the result of an async function, a scheduler submission or a thread pool submission. All three work with `await`, `when_all`, `when_any` and `wait_for`. There is no separate `task<T>` type. Keep `thread<T>` for callers that need a dedicated native thread and its identity.

The current [freestanding executor](../../src/stdlib/concurrency/executor.jvav) exposes static operations on shared runtime state. Replace it with a `scheduler` instance that owns its ready queue, timers and event provider. Choose the scheduler at the entry point. Nested async calls inherit it, and `async main` supplies a default. Keep `run_one()`, `wait_one()`, `set_clock` and `set_wait` available on the instance for applications that drive their own loop.

Use a `thread_pool` independently for synchronous work. Allow a default configuration, a worker count such as `thread_pool(4)` and named options for finer control. A scheduler can run without worker threads, including on freestanding targets. Multiple schedulers can share a pool. When a worker finishes, it signals the scheduler where each waiter suspended. That scheduler resumes the waiter on its own thread.

```jvav
val sched = scheduler()
val pool = thread_pool(4)
val result: awaitable<int> = pool.submit { compute() }
val pending: awaitable<int> = sched.submit { transform_async(result) }
val answer = sched.run(pending)
```

Here `compute()` returns an integer and `transform_async` awaits its input. Submitting the async call starts it under `sched` and exposes its final result through a single `awaitable<int>`.

| Operation | Proposed behavior |
| --- | --- |
| `pending.done()` and `pending.result()` | Preserve the current completion check and completed result or exception. Neither operation drives a scheduler. |
| `await pending` | Suspend the caller if needed. Resume on the scheduler where it suspended. |
| `pending.join()` | Block the calling thread. Reject a wait that would block the scheduler needed to complete the operation. |
| `sched.run(pending)` | Drive the selected scheduler until the operation completes, then return its result or rethrow its exception. |

Open questions include the error for a self-blocking join, queue saturation and the lifetime of pending work during shutdown. See [nested parallelism](#nested-parallelism-and-work-stealing) for waits inside parallel algorithms.

### Cross-thread transfers and captures

**Decision.** Infer exclusive transfers at compile time and retain explicit `move x`. Distinguish the ability to transfer ownership to another thread (`sendable`) from the ability to share access across threads (`shareable`). These are working names. Check captures, arguments and results at thread boundaries. Include destruction on the receiving thread in the transfer check. A guard that must unlock on its acquiring thread cannot cross that boundary by ownership.

For a one-shot submission, allow an ordinary capture to transfer an independently owned mutable object when the compiler can prove exclusive access. Track active references and views and aliases to the same mutable state, including references stored in other objects. Check the handoff when the work is submitted, even if the worker starts later.

```jvav
val buffer = make_buffer()
val work = pool.submit { process(buffer) }
```

If `buffer` is a mutable class instance, a later conflicting access through `buffer` or an alias prevents this transfer. An explicit `move buffer` consumes the source binding under the [existing move rules](chapters/access.tex). The same alias, lifetime and thread-affinity checks apply. Reject an unproven transfer and identify the conflicting use or existing reference when known.

A callback passed to [parallel `for_each`](#parallel-consumption-and-side-effects) can run concurrently with itself. Moving a captured object into that callback once still leaves multiple invocations accessing it. Require safe sharing for common state. Reject unsynchronized updates to a captured counter and allow atomic increments on the same shared atomic storage. Neither a `val` binding nor thread-safe reference counting guarantees safe access to an object's fields.

### Cross-thread access

**Decision.** Determine how long another thread can access the original storage. Allow a worker to access existing storage when the compiler can prove on every control-flow path that the storage remains alive and stable until the worker finishes using it, including cleanup. Check aliases under the [cross-thread access rules](#cross-thread-transfers-and-captures). Shared reads require safe sharing. Exclusive access prevents conflicting access by the caller and other workers.

```jvav
val work = pool.submit { process(data) }
await work
modify(data)
```

Here `process` reads the original data in place and returns no reference to it. Completion of `work` permits the caller to modify the data again. A timeout, a cancellation request or selection of another task by `when_any` leaves the access restrictions in force while the worker can still access the data. Dropping the handle alone proves nothing about completion.

A synchronous parallel terminal operation such as [`for_each`](#parallel-algorithm-failures) finishes all started work before returning or throwing. For asynchronous work, use a proven completion point or the [task group](#structured-concurrency) that owns the work. Group cleanup covers early returns, exceptions and cancellation. A task started inside the scope must actually be tracked by the group for its exit to provide that guarantee. Reject the access if any exit could destroy the storage too early.

### Disjoint writable ranges

**Decision.** Allow workers to modify separate regions of the same storage under the [cross-thread access rules](#cross-thread-access). Support three ways to establish that the regions are disjoint.

| Form | Guarantee |
| --- | --- |
| `data.subspan(0, 512)` and `data.subspan(512, 512)` | Allow direct access when the compiler can prove that the element ranges do not overlap. |
| `val [left, right] = data.split_at(i)` | A checked split at a runtime index gives the first `i` elements to `left` and the remaining elements to `right`. Either side can be empty. |
| `data.chunks(n)` | For positive `n`, yield consecutive nonoverlapping views of up to `n` elements. Only the last chunk can be shorter. |

```jvav
data.chunks(1024).as_parallel().for_each { process(it) }
image.rows().as_parallel().for_each { apply_filter(it) }
```

Each view preserves the source's element permissions. A row iterator can grant parallel write access when its rows occupy disjoint storage. The guarantee covers the element slots. Two distinct slots can still reference the same mutable object. Reject conflicting accesses through aliases, including the original span, while a worker has exclusive access.

If ordinary range analysis is inconclusive, use a checked split or a partitioning iterator to establish disjointness. [I/O chunks](#iterating-over-lines-and-byte-chunks) may reuse a buffer between iterations and carry no such guarantee.

### Available parallelism and concurrency defaults

**Decision.** Add `available_parallelism()` alongside [`hardware_concurrency()`](../../src/stdlib/concurrency/thread.jvav) in `std.concurrency.thread`. Keep `hardware_concurrency()` as the number of online logical processors, or zero when unknown. Use `available_parallelism()` to estimate how many CPU workers the current process can use, accounting for processor affinity and CPU quotas where the platform exposes them.

| Operation | Default |
| --- | --- |
| `thread_pool()` | Use the available parallelism at construction, with at least one worker. An explicit worker count takes precedence. |
| `as_parallel()` | Use the selected pool's `worker_count` as the stage's parallelism limit. |
| `as_concurrent()` | Use the stage's scheduler setting `default_concurrency`, which defaults to 16. An explicit limit on the adapter takes precedence. |
| `prefetch` | Keep the [additional allowance](#prefetch-and-backpressure) at zero unless specified. |

```jvav
val sched = scheduler(default_concurrency: 32)
val downloads = urls.as_concurrent(scheduler: sched)
val limited = urls.as_concurrent(8, scheduler: sched)
```

The first stage allows up to 32 active operations and the second up to eight. Each [pipeline stage](#pipeline-stages-and-fusion) has its own limit. The scheduler setting controls overlapping operations independently of the number of worker threads, including on a single event thread.

### Thread pool selection for parallel stages

**Decision.** Each [parallel stage](#pipeline-stages-and-fusion) uses the first available pool in the following list.

1. Use the pool passed to `as_parallel(pool)`.
2. Inside a parallel algorithm, inherit the enclosing operation's pool.
3. Otherwise use the current scheduler's configured pool, if present. For example, `scheduler(pool: pool)` lets several schedulers share a pool.
4. Otherwise use the process-wide shared pool. The runtime owns this pool and initializes it on first use. This also covers synchronous callers with no current scheduler.

`as_parallel(4)` follows the same selection rules as `as_parallel()` and limits this stage to at most four workers from the selected pool. It neither creates a dedicated pool nor changes the pool's size. With two workers available the stage can use at most two. With eight workers it can use up to four, leaving the pool free to schedule other work.

### Nested parallelism and work stealing

**Decision.** Nested parallel algorithms sharing a pool must make progress even when every worker has entered an outer operation. A worker can run inner work directly, including the entire inner operation sequentially when no other worker is available. A pool with one worker must support this case.

```jvav
images.as_parallel(8).for_each { image ->
    image.rows.as_parallel(4).for_each { row ->
        process(row)
    }
}
```

Each image permits up to four workers to process its rows, including the worker that entered the inner loop. All invocations share the selected pool's workers. Nesting creates no additional pool. Only an explicit pool argument switches pools.

While waiting for a nested operation, a worker may help only with that operation and its descendants. This prevents reentry into unrelated callbacks, including other iterations of the outer loop. Ordinary `thread.join()` and `awaitable.join()` retain their existing semantics. The progress guarantee covers worker exhaustion within one pool. User code can still deadlock through cyclic dependencies, for example if a child needs a lock held by its waiting parent.

**Direction.** First support scoped helping and sequential fallback with synchronized queues. Then add work stealing to the [thread pool](../../src/stdlib/concurrency/thread_pool.jvav). Keep external submissions in a shared FIFO queue. Let workers take the newest local task from their own deque and let idle workers steal the oldest eligible task from another deque. A worker helping during a wait remains subject to the scope restriction. Use measurements to guide decisions about lock-free deques, batch stealing and task size.

### Structured concurrency

**Decision.** Give `task_group` two forms with the same lifetime rules. A local group uses RAII. The receiver lambda creates a group for the duration of its body and lets the caller await the result of the whole scope.

```jvav
async fun download_both(first: url, second: url) {
    val group = task_group()
    group.fork { download(first, cancel: token) }
    group.fork { download(second, cancel: token) }
}
```

```jvav
val result = await task_group {
    val user = fork { load_user() }
    val posts = fork { load_posts() }
    page(await user, await posts)
}
```

On normal exit the group waits for all its children, including children whose results the caller never reads. If an exception or cancellation unwinds the scope, the group requests cooperative cancellation of unfinished children and waits for them. In both forms, [asynchronous destruction](#implicit-suspension-during-destruction) can suspend the caller. The scope finishes only after every child has completed its own [cleanup](#cancellation-during-asynchronous-destruction). Any storage accessed by a child must remain valid through its last use, including during cleanup.

**Direction.** Register each child before invoking its closure. Jvav starts an async call immediately, so passing an already started operation to `fork` would be too late to control its start. Return an `awaitable<T>` for an individual result. Keep scheduling separate from group ownership.

### Async context

**Decision.** Use `concept interface async_context` as the compile-time constraint on receivers supplied by `fork` and concurrent sequence operations. Each operation supplies a concrete receiver. The concept requires no common storage layout or runtime interface dispatch. A generic helper can accept a receiver as `C: async_context`. The caller of `fork` need only supply the lambda.

**Direction.** Expose three read-only properties using [property requirements in concepts](#property-requirements-in-concepts).

```jvav
concept interface async_context {
    val token: cancellation_token
    val scheduler: scheduler
    val deadline: instant?
}
```

`token` reports cancellation of this operation. `scheduler` identifies the scheduler on which it resumes. `deadline` is a monotonic instant, or `null` when no deadline applies. A receiver may compute a property from its enclosing scope. Keep element indices specific to sequence operations such as `map_indexed`.

### Cancellation in receiver lambdas

**Decision.** Expose the current operation's read-only `token` through the [async context](#async-context) receiver in `fork` and [concurrent sequence operations](#parallel-and-concurrent-sequences). In `map`, `it` remains the input element. Pass `token` explicitly to any call that should respond to cancellation.

```jvav
val images = await urls.as_concurrent(8, cancel: source.token)
    .map { await download(it, cancel: token) }
    .take(3)
    .to_vector()
```

In this example, either `source.cancel()` or [early termination](#element-failures-and-early-termination) by `take(3)` signals the token for outstanding downloads. Ending the traversal leaves the caller's cancellation source untouched. In `fork`, the token reflects the group's cancellation request, including cancellation after a [sibling fails](#task-group-failures).

Writing `download(it)` still works. The call receives no implicit token, so the traversal may have to wait for it to finish. [Asynchronous cleanup](#cancellation-during-asynchronous-destruction) retains its own cancellation policy.

### Child task state and storage access

**Decision.** Prefer to keep mutable working storage local to each child. Share read-only inputs and pass results back to the parent through return values. For example, each call to `receive` below reads from a distinct connection into its own buffer. The parent receives two byte counts.

```jvav
async fun receive(socket: tcp_socket): awaitable<usize> {
    var buffer: byte[4096] = {}
    val count = await socket.read_async(buffer)
    process(buffer, count)
    return count
}

val total = await task_group {
    val first = fork { receive(socket1) }
    val second = fork { receive(socket2) }
    (await first) + (await second)
}
```

Each buffer stays in its coroutine frame while the read is pending. The child processes only the bytes read. A child that needs mutable access to a parent's storage follows the existing [exclusive access rules for I/O](#stream-io-and-write-progress). While the read has exclusive access, neither the parent nor a sibling may access the destination. Requesting cancellation or ending a wait does not establish that the read has stopped accessing it.

### Task group failures

**Decision.** Both [task group forms](#structured-concurrency) fail fast. The first unhandled child failure to reach the group triggers a cooperative cancellation request to unfinished siblings. The group waits for every child to finish cleanup before propagating that failure. Concurrent failures can arrive in any order. A sibling's response to the cancellation request cannot replace the triggering failure.

If the scope body throws its own exception, that exception takes precedence during unwinding. External cancellation alone propagates `async_error.cancelled`. The group reports a single exception. A local group's implicit [asynchronous destruction](#implicit-suspension-during-destruction) contributes possible child failures to the enclosing function's inferred exception set even when the caller never awaits a child.

Handle an optional operation's failure inside the child to let its siblings continue.

```jvav
await task_group {
    fork { try? await download(avatar) }
    fork { download(profile) }
}
```

Catching an exception while reading the child's result handles only that read. The group keeps its failure regardless of whether anyone observed the result.

```jvav
await task_group {
    val child = fork { download(avatar) }
    try? await child
}
```

If the download fails here, the outer `await` still throws. This design needs no per-child observation flag, supervisor mode or exception collection.

### Asynchronous generators and sequences

**Decision.** Mirror the roles of [`generator<T>`](../../src/stdlib/concurrency/coroutine.jvav) and [`sequence<T, I>`](../../src/stdlib/collections/sequence.jvav). An `async fun` that produces elements with `yield` declares `async_generator<T>` and may use `await` between yields. Lazy algorithms compose through `async_sequence<T, I>`, where `I` preserves the concrete iterator type.

Both types satisfy the existing [`async_iterable<T>` concept](../../src/stdlib/concurrency/async.jvav). Define common operations such as `filter`, `map` and `take` on that constraint and use UFCS so that generators, sequence adapters and queue receivers can use them directly.

```jvav
async fun numbers(): async_generator<int> {
    for (n in 0..10) {
        await 100.milliseconds
        yield n
    }
}

val values = numbers().filter { it > 3 }.map { it * 2 }.take(2)
for await (value in values) println(value)
```

### Lazy start and suspension at yield

**Decision.** Calling an asynchronous generator evaluates its arguments and returns a source. Neither that call nor `async_iterator()` runs the generator body. The first call to `has_next_async()` starts the body for that traversal. A generator that opens a connection in its body therefore opens none when consumed through `take(0)`.

```jvav
val source = numbers()
val cursor = source.async_iterator()
if (await cursor.has_next_async()) {
    val first = cursor.next()
    println(first)
}
```

The first delay in `numbers` starts at the call to `has_next_async()`. Each `yield` makes one element available and suspends the producer. Further checks before `next()` preserve that element. The synchronous call to `next()` consumes it. Only a subsequent request resumes the body, so printing the first value above never starts the second delay.

An asynchronous generator performs no background production or speculative reads on its own. An explicit adapter such as [`as_concurrent()`](#prefetch-and-backpressure) may request more input ahead of downstream consumption, subject to its limits.

### Repeated traversal of asynchronous generators

**Decision.** Each call to `async_iterator()` on the same `async_generator<T>` creates an independent traversal with the original arguments. Each traversal has its own logical coroutine frame, local variables and position. Exhaustion and an early `break` both finish [asynchronous cleanup](#cancellation-during-asynchronous-destruction) for that traversal. A later traversal runs the generator body from the beginning on its first request.

```jvav
val source = numbers()
for await (n in source) {
    println(n)
    break
}
for await (n in source.take(2)) println(n)
```

With `numbers` above, the first loop prints 0. The second prints 0 and 1. Each traversal executes the delays again.

References in the original arguments still designate the same objects. A generator reading from a socket supplied by the caller reads from its current position on each traversal. Opening a connection inside the generator body gives each traversal its own connection. An `async_sequence<T, I>` follows its source's traversal semantics. For example, iterators over an [`async_receiver<T>`](../../src/stdlib/concurrency/async.jvav) consume from the same queue. The `async_iterable<T>` constraint alone gives no guarantee of replay.

### Cancellation and timeouts in asynchronous iteration

**Decision.** Give each traversal its own [async context](#async-context). The consumer can combine three adapters on an asynchronous source. The generator body can read the traversal's `token` and pass it explicitly to cancellable operations.

| Adapter | Effect |
| --- | --- |
| `with_cancellation(token)` | Request cooperative cancellation of this traversal when the supplied token is signalled. |
| `with_timeout(duration)` | Start a fresh budget each time the adapter requests its next element. Stop timing when the element or end of input is ready. Time spent processing a delivered element in the loop body is excluded. |
| `with_deadline(instant)` | Use one absolute monotonic deadline across the traversal. Time spent in the loop body consumes the remaining budget. The adapter does not interrupt the loop body. |

When both time limits apply, the earlier expiry bounds the current request. A repeated check for an already buffered element starts no new request. Constructing the adapter starts no timer.

```jvav
val per_message = messages(socket).with_timeout(5.seconds).filter { it.valid }
val per_match = messages(socket).filter { it.valid }.with_timeout(5.seconds)
```

In `per_message`, each raw message satisfies one timed request, even when the filter rejects it. In `per_match`, one request spans the search for the next valid message. Rejected messages do not restart that timer.

On expiry or external cancellation, request cancellation of pending work and follow the [I/O buffer access rules](#io-timeouts-and-cancellation) before reporting `async_error.timeout` or `async_error.cancelled`, respectively. [Asynchronous cleanup](#cancellation-during-asynchronous-destruction) can outlast the budget. Ending a traversal leaves the caller's cancellation source untouched.

**Decision.** If `async_error.timeout` escapes a request for the next element, the current traversal ends. Ordinary exception unwinding runs asynchronous cleanup and releases the traversal's coroutine frame. Catching the exception outside the traversal cannot resume that iterator. A caller can start a [new traversal](#repeated-traversal-of-asynchronous-generators) of a reusable source.

An externally owned reader that remains usable keeps the progress guaranteed by its own contract. For example, a new traversal can [resume a partial frame](#resuming-a-frame-after-timeout-or-cancellation) on the same reader. State held only in the old coroutine frame is lost.

For recovery within a traversal, give the individual read a timeout and catch it inside the generator before it escapes. The generator can then retry or send a heartbeat using ordinary control flow. This handles the read's own timeout. An outer `with_timeout` still limits the entire request for an element. Defer a dedicated `on_idle` adapter.

### Parallel and concurrent sequences

**Decision.** Use `as_parallel()` for parallel computation and `as_concurrent()` for overlapping asynchronous operations. Both adapters preserve input order by default. Reuse [sequence operations](../../src/stdlib/README.md#lazy-sequences) such as `map`, `filter` and `take`. A filter preserves the relative order of the elements it keeps. The ordering guarantee applies to the results a consumer receives. Calls to a transform and their side effects can occur out of order.

Call `unordered()` to let downstream operations consume ready results without waiting for earlier inputs. This permits any delivery order, including input order. It does not guarantee strict completion order.

```jvav
val thumbnails = images.as_parallel().map { resize(it) }.to_vector()
val first_two = await urls.as_concurrent(3).map { await download(it) }.take(2).to_vector()
val any_two = await urls.as_concurrent(3).unordered().map { await download(it) }.take(2).to_vector()
```

For inputs A, B and C, `first_two` contains A and B in that order even if B finishes first. If B and C are ready while A is still pending, the unordered sequence may pass B and C to `take(2)`.

### Pipeline stages and fusion

**Decision.** Each explicit `as_concurrent` or `as_parallel` starts a stage with its own execution limit and [backpressure](#prefetch-and-backpressure). Consecutive element-wise operations such as `map` and `filter` fuse into that stage. They run in pipeline order for each input and share one execution slot for that input, including across explicit waits. A rejected element skips the remaining operations in the stage.

```jvav
val uploads = urls.as_concurrent(8)
    .map { await download(it) }
    .map { decode(it) }
    .map { await upload(it) }
```

At most eight inputs are active across all three operations combined. To let downloading, decoding and uploading progress independently, give each operation its own stage.

```jvav
val uploads = urls.as_concurrent(32)
    .map { await download(it) }
    .as_parallel(4)
    .map { decode(it) }
    .as_concurrent(16)
    .map { await upload(it) }
```

Here the limits are 32 downloads, four parallel decodes and 16 uploads. A slow upload stage eventually slows input consumption upstream. Fusion must preserve [element failures and early termination](#element-failures-and-early-termination).

### Ordering across pipeline stages

**Decision.** Intermediate stages may pass ready elements downstream out of input order. Restore logical input order wherever an operation depends on it, including delivery to `for await` or `to_vector()`. A stage boundary alone requires no reordering. An implementation may track positions instead of physically sorting or buffering every result. It must respect [backpressure](#prefetch-and-backpressure) and preserve the position of each [element failure](#element-failures-and-early-termination).

```jvav
val uploads = urls.as_concurrent(8)
    .map { await download(it) }
    .as_parallel(4)
    .map { decode(it) }
    .take(10)
    .as_concurrent(8)
    .map { await upload(it) }
```

Decoding the second input may start while the first is still downloading. On success, `take(10)` selects the decoded results for the first ten inputs. Uploads may finish in any order. Calling `unordered()` before `take(10)` permits any ten ready results. Calling it after `take(10)` leaves the selection intact and relaxes delivery order downstream.

Apply the same rule to operations such as `first`, `last`, `drop`, `take_while`, `drop_while`, `map_indexed`, `zip` and `windowed`. For example, after an ordered filter, `map_indexed` assigns consecutive indices to surviving elements in their original relative order.

### Parallel consumption and side effects

**Decision.** After `as_parallel()`, `for_each` may run actions in parallel even on an ordered sequence. Their side effects can occur in any order without an explicit `unordered()` call. Use an ordinary `for` loop to consume results one at a time in [delivery order](#ordering-across-pipeline-stages). This covers ordered consumption without a separate `for_each_ordered` operation.

```jvav
numbers.as_parallel().for_each {
    println(compute(it))
}

for (result in numbers.as_parallel().map { compute(it) }) {
    println(result)
}
```

Both forms can compute results in parallel. The loop prints them in input order. Any side effects inside `compute` can still occur out of order.

### Parallel consuming iteration

**Direction.** Preserve the [two ownership forms](#sequential-consuming-iteration). While holding exclusive access to a container, transfer elements to workers in source order. An element leaves the container when the work takes ownership, even if the callback later fails or is cancelled. Reserving an index alone does not consume it. Workers may execute or steal already transferred work in any order. `unordered()` changes result delivery only.

On [early termination](#element-failures-and-early-termination), stop taking elements and wait for all started work to finish cleanup. Each transferred element has exactly one owner responsible for its cleanup. Restore the untouched suffix in order before relinquishing exclusive access. For example, if workers have taken A through E when C fails, the caller retains F onward even if B and E were still running. With an explicitly moved container, workers may partition it freely and the traversal destroys any remaining elements on exit.

```jvav
files.take(3).as_parallel().for_each { move file -> process(move file) }
val results = jobs.as_parallel().map { move job -> run(move job) }.take(3).to_vector()
```

The first pipeline limits the source to at most three transfers. The second limits delivery to three results. It may already have transferred additional jobs within the stage's execution and buffering limits. Discarding their results cannot restore those jobs. A consuming adapter must preserve an upstream input limit even when stages are fused. `take(0)` requests no elements.

### Parallel reductions

**Decision.** Keep the existing [sequence operations](../../src/stdlib/collections/sequence.jvav) and their empty-input results. The following rules govern reductions after `as_parallel()`.

| Operation | Evaluation | Empty input |
| --- | --- | --- |
| `fold(initial, combine)` | Apply `initial` once and fold strictly from the left in delivery order. Upstream transforms can run in parallel. | `initial` |
| `reduce(combine)` | Combine adjacent groups in a fixed tree, preserving the logical order of the leaves. A single element is its own result. | `null` |
| `unordered().reduce(combine)` | Permit both regrouping and permutation. | `null` |

For ordered inputs A, B, C and D, the tree may compute `(A + B) + (C + D)`. Combining A with C before B would change the input order. Associativity makes the ordered result independent of grouping. With [`unordered()`](#ordering-across-pipeline-stages), a result independent of both grouping and permutation also requires commutativity. A subsequent `fold` still folds left over the order it receives.

```jvav
val ordered = values.as_parallel().sum()
val relaxed = values.as_parallel().unordered().sum()
val sequential = values.as_parallel().fold(0.0) { acc, x -> acc + x }
```

For floating-point inputs, ordered `sum()` and `reduce` use fixed partition boundaries and a fixed merge order. With identical ordered inputs, deterministic operations and the same floating-point environment, changing the worker count or scheduling must preserve the result. Rounding can still produce a different answer from a left fold. Use `fold` for strict sequential accumulation. The relaxed sum may vary between executions. An empty sum returns zero.

**Direction.** Specialize `sum`, `average`, `min`, `max` and `count` where useful. Fuse element-wise transforms into a reduction when doing so preserves its evaluation rules. Consider `fold_chunks(size, initial, combine)` for explicit fixed-size groups. It applies the initial value once per chunk and yields one partial result per chunk for a subsequent reduction.

### Explicit await in concurrent maps

**Decision.** Infer the element type of a concurrent `map` from the value returned by its lambda. Preserve an `awaitable<T>` as an element unless the lambda explicitly awaits it. Suppose `download` returns `awaitable<image>`.

```jvav
val images = urls.as_concurrent(8).map { await download(it) }
val tasks = urls.as_concurrent(8).map { download(it) }
```

The [sequence adapters](#asynchronous-generators-and-sequences) infer their concrete iterator types. The element type of `images` is `image` and that of `tasks` is `awaitable<image>`. In the first form a download failure is an [element failure](#element-failures-and-early-termination). In the second, the transform can finish as soon as it returns the handle. The handle carries the download's eventual result or exception.

An outer `await` on `to_vector()` waits for collection. It preserves the element type. Likewise, [asynchronous iteration](../../src/stdlib/README.md#asynchronous-iteration) over `tasks` yields handles. Use `await task` in the loop to read each image.

**Decision.** A transform that returns a task handle finishes as soon as it returns the handle. Any following [fused operations](#pipeline-stages-and-fusion) receive the handle as an ordinary value. Once the stage finishes processing that input, it releases its execution slot even if the task is pending. A handle awaiting delivery counts as a completed element under the [prefetch limits](#prefetch-and-backpressure).

In `images`, at most eight downloads run at once. In `tasks`, collecting the handles can start every download before any finishes. The consumer decides when to await a delivered handle. The sequence does not automatically join or cancel the underlying task on account of its result type. Explicitly supplied cancellation tokens and the lifetime requirements of any data accessed by reference still apply.

### Prefetch and backpressure

**Decision.** In `as_concurrent(concurrency, prefetch: n)`, `prefetch` defaults to zero. It gives the stage room for extra elements when completed results are waiting for delivery. Each stage enforces both limits, including after `unordered()`.

- At most `concurrency` operations may run at once.
- At most `concurrency + prefetch` elements may be in progress or awaiting delivery in total.

When either limit prevents starting another operation, the stage stops pulling from its input. A completed result still occupies a slot until the stage delivers or discards it. A slow consumer can therefore slow upstream stages. These limits count elements. Their memory cost depends on the size of each element.

```jvav
val downloads = urls.as_concurrent(4, prefetch: 2).map { await download(it) }
```

Suppose A is still running and B, C and D are waiting for A to be delivered first. With the default `prefetch: 0`, all four slots are occupied. With `prefetch: 2`, the stage can start E and F. It must wait for a slot to open before requesting G, even if E and F finish first.

### Parallel algorithm failures

**Decision.** Parallel sequence operations such as `map` and `filter` associate a failure with its input element. Apply the [element delivery rules](#element-failures-and-early-termination) even when the implementation fuses the transform with a terminal operation.

```jvav
val first_three = images.as_parallel().map { decode(it) }.take(3).to_vector()
images.as_parallel().for_each { save(it) }
val total = numbers.as_parallel().reduce { a, b -> combine(a, b) }
```

In the first example, a speculative failure decoding the fourth image cannot spoil the first three ordered results. In the other examples, an exception escaping `save` or `combine` fails the terminal operation immediately. Stop assigning new work, request cooperative cancellation of outstanding work and wait for all started work to finish cleanup before rethrowing the triggering exception. As with [task groups](#task-group-failures), concurrent failures can race. The caller receives one exception, which may come from a later input even in an ordered pipeline. Files already saved remain saved.

### Element failures and early termination

**Decision.** Parallel and concurrent sequences keep each element's value or exception in the same [delivery order](#parallel-and-concurrent-sequences). An exception occupies a slot under the [prefetch limits](#prefetch-and-backpressure) until delivered or discarded. Propagate it when the consumer requests that element. If the sequence uses a [task group](#task-group-failures), capture element failures inside the child so that speculative work cannot trigger group-wide cancellation.

```jvav
val images = await urls.as_concurrent(8, prefetch: 16).map { await download(it) }.take(3).to_vector()
```

If the first three downloads succeed, a failure of the fourth cannot change this ordered result, even if the fourth finishes first. With `unordered()`, the failure propagates if it is among the first three outcomes delivered. Neither form skips a delivered failure to search for another success.

When `take`, `first`, `find` or `any` has enough information to finish, or a consumer leaves a `for await` loop early, stop requesting input. Request cooperative cancellation of outstanding work owned by this traversal, wait for it to finish safely, then release unconsumed values and exceptions. Complete [asynchronous cleanup](#cancellation-during-asynchronous-destruction) before leaving the traversal. Cancellation cannot undo side effects that have already occurred.

Failures of cleanup itself follow the [asynchronous destructor rules](#implicit-suspension-during-destruction). They may propagate on a normal exit, including an early `break`. During unwinding, preserve the exception or cancellation already in flight.

### JSON values and output

Use the [serialization defaults and annotations](#serialization-defaults-and-annotations) for record and field options. Apply the shared [decoding limits](#decoding-limits) when parsing a document or decoding a typed value.

**Proposal.** Keep field mapping in `std.serialization` and JSON syntax in `std.serialization.json`. Use `json.encode(value)` and `json.decode<T>(text)` for typed data. Derive mappings for ordinary public fields at compile time and respect constructor defaults, access and initialization rules. A missing field may use a declared default. An explicit JSON null requires a nullable destination. Reject duplicate keys and numeric overflow by default. Include the byte offset and field path in decoding errors.

Use `json.parse(text)` to inspect a document without declaring a type for the whole response. Each step states the expected shape. Arrays accept integer indices where objects accept names. Use `get<T>()` to decode the current node, including a selected subtree.

```jvav
val users = root.object("data").array("users")
val name = users.object(0).get<string>("name")
```

Build values with receiver closures. An object accepts named fields and an array accepts elements. Both accept nested objects and arrays. Ordinary loops and conditions control which values are included.

```jvav
println(json.object {
    field("success", true)
    array("users") {
        for (user in users) {
            object {
                field("name", user.get<string>("name"))
            }
        }
    }
})
```

The same expression can initialize a variable or appear as an argument to `print` or `println` with any supported destination. Construction runs once at expression evaluation. A saved value can be read or printed repeatedly without rerunning the closure.

Treat elimination of intermediate objects as a general optimization. For example, `println(hex(114))` passes a value and radix to the formatter. A JSON constructor immediately consumed by a printer can likewise avoid intermediate allocations when observable behavior is preserved. Preserve argument evaluation order, side effects, validation, exceptions, object lifetimes and output ordering. If a later field throws during construction, the outer print call must have emitted no bytes from the unfinished value. Keep the intermediate value whenever the optimization cannot preserve these guarantees.

### Data exchange and asynchronous work

- **Current modules.** `std.concurrency.async` starts work at the call and supplies `awaitable<T>`. Import `std.concurrency.coroutine` separately for manual `coroutine<T>` and lazy `generator<T>` without an event loop.
- **Concurrency.** The [async library](../../src/stdlib/README.md#asynchronous-tasks) includes cooperative cancellation, timeouts, `when_any` and a bounded [`async_queue<T>`](../../src/stdlib/README.md#bounded-asynchronous-queues) with backpressure. Destructure it into a sender and a receiver. Releasing the last handle to either end closes that end. Use `_async` for counterparts returning `awaitable<T>`. Cancellation requests must not release active buffers before completion. Offer a thread pool separately from the single-threaded loop.
- **Networking.** Extend the blocking UDP and WebSocket APIs with deadlines. Share one monotonic deadline across HTTP resolution, connection and I/O. Report timeout and cancellation separately.
- **Structured data.** Use [JSON values and output](#json-values-and-output) to combine typed records with dynamic documents.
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
