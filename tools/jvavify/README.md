# Jvavify

Jvavify translates a small subset of Java into editable Jvav source. Run it from the repository root with JDK 27. It uses the JDK compiler's public tree and symbol APIs. No project build or dependency download is required.

```sh
java tools/jvavify/Jvavify.java path/to/Vector3.java --output out
java tools/jvavify/Jvavify.java path/to/geometry --output out-geometry
java tools/jvavify/Jvavify.java path/to/src/main/java --output out-project
java tools/jvavify/Jvavify.java path/to/src --output out-port --classpath path/to/library.jar --external
```

Pass one file or a directory containing the source packages. All Java files in the directory tree are analyzed together. Include the sources of referenced application classes. Choose a fresh destination on subsequent runs.

A single package keeps the flat output layout and unnamed Jvav namespace. For multiple packages, each declared package becomes a Jvav namespace and a directory path. For example, `shapes.api.Box` in `Box.java` goes to `shapes/api/Box.jvav`. The translator qualifies references across namespaces according to the symbols resolved by Java, including references through wildcard and static imports. Two packages can each declare a type named `Box`. A named package's entry point gets a separate `j_entry.jvav` in the output root. Use all the generated files together.

The tool calls `javac` parsing and type analysis with annotation processing disabled. It does not generate Java bytecode for the input, execute the input, or invoke Mamba. Java diagnostics and unsupported constructs stop translation before output begins. Existing files are never overwritten.

### Projects with third-party dependencies

`--classpath` supplies the Java compiler's class path for symbol resolution. Use the host platform's path separator for multiple entries. The default translation still rejects calls and types without a supported mapping.

`--external` lets a port in progress refer to resolved third-party types and members. It keeps qualified references and writes `external.tsv` alongside the output when bindings are needed. Each row identifies the referring file, Java type, expected Jvav type and, when relevant, member. The member column is empty for a type reference. The same naming rules apply to nested classes, static companions, static accessors and functional interface adapters as for translated source.

Supply compatible Jvav declarations and implementations before building these files. The list records direct requirements encountered by the emitter. It cannot supply transitive library dependencies or check a binding's behavior. No Java runtime bridge, placeholder bodies or fallback for unresolved Java names is generated. Platform modules named `java.*` and `jdk.*` still require specific mappings.

### Built-in third-party mappings

These mappings work without `--external` when javac can resolve the library. They take precedence over external bindings.

| Java | Jvav |
| --- | --- |
| Guava `ImmutableList`, `ImmutableSet`, `ImmutableMap` | Mutable `vector`, `hash_set`, `hash_map` |
| Guava `Lists.newArrayList`, `Sets.newHashSet`, `Maps.newHashMap` | Empty containers and selected copy or element overloads |
| DataFixerUpper and Apache Commons Lang `Pair` | `std.utility.pair` with `first` and `second` |
| DataFixerUpper `Function3` through `Function16` | Function types |
| SLF4J `Logger` | `std.io.logging.named_logger` |

Guava factories include `of`, selected `copyOf` overloads and inline `builder().add(...).build()` or `builder().put(...).buildOrThrow()` chains. Shared builders, duplicate checks and immutable views require review. Pairs support two-argument construction, `of` and the corresponding component getters.

`LoggerFactory.getLogger` accepts a name or class literal. Mojang's zero-argument `LogUtils.getLogger()` uses the enclosing type name. Both select standard error and the Jvav logger's default threshold. Level checks use the destination's `enabled` property. Logging calls accept a single string or a literal with one unescaped `{}` per supported printable argument. The emitter splits the literal into arguments to `println`. Markers, throwable payloads, arbitrary object formatting and Java logging configuration require manual conversion.

### UUIDs, paths and futures

Keep `j_uuid.jvav`, `j_path.jvav` and `j_future.jvav` beside the launcher. It copies the adapters required by the translated sources.

- `UUID` wraps `std.utility.uuid`. Construction from signed halves, canonical text parsing, random version 4 generation, bit accessors, version, variant, formatting, value equality, hashing and signed comparison are mapped. Review noncanonical inputs and code that relies on Java object identity.
- `Path.of` and `Paths.get` accept strings. The adapter supports component iteration and indexing, root, parent, file name, subpaths, resolution, sibling resolution, normalization, absolute and relative paths, and component prefix and suffix tests. The parent of a bare name is null. Selected `Files` operations cover existence and kind checks, size, directory creation and text reads and writes with default options. Paths use host syntax and case-sensitive text comparisons. Review links, drive-relative paths and filesystem errors. Custom providers and URI conversion require manual work.
- `CompletableFuture<T>` and `CompletionStage<T>` share a desktop adapter. It provides manual completion, completed and failed factories, status, cancellation, `getNow`, untimed `get` and `join`, `thenApply`, `thenCompose`, `thenAccept`, `thenRun`, `thenCombine`, `allOf` and `anyOf`. An empty `allOf` succeeds immediately and an empty `anyOf` stays pending. A wildcard completion handle supports status, cancellation and group operations. Use a concrete type to read results.
- Submit `supplyAsync`, `runAsync`, `thenApplyAsync`, `thenAcceptAsync` and `thenRunAsync` on the event thread. Java `Executor` parameters map to a Jvav `thread_pool`. Omitting one selects a shared pool. Custom executor implementations require manual conversion. Only worker actions run on the pool. Review captured objects for thread safety and keep completion operations on the event thread. Cancellation does not interrupt workers.
- `get` and `join` use the same wait. A failed future and a cancelled future raise distinct Jvav errors. Dependent stages propagate unsuccessful completion as failure. Exceptional completion accepts a supported inline exception constructor and evaluates its message without retaining the throwable. Value callbacks expect non-null input. Use `thenRun` for completion-only actions. Review null payloads, `Void`, blocking waits and Java exception handlers.

### Anonymous classes and class literals

A supported anonymous subclass or interface implementation becomes a separate class in the same namespace. Its name includes the enclosing top-level class and the source position. Constructor arguments go to the base constructor in Java order. References to effectively final locals use capture fields. Access to enclosing instance members uses an outer handle. An anonymous implementation of a mapped Java functional interface becomes a callable bound to one instance, so repeated calls share its fields. Nested anonymous classes, qualified base construction, initializer blocks and anonymous subclasses of inner classes need manual conversion.

Keep `j_types.jvav` beside the launcher. It provides fresh identities for `new Object()`, a UTF-8 builder for selected `StringBuilder` constructors and appends, and class tokens for `Class<T>` and `Class<?>`. Class literals carry binary, simple and canonical names, flags and the transitive Java supertype names. Token equality assumes one class loader. Calls to `getClass()` through translated class receivers use virtual dispatch when subclasses can override the generated query. Calls through arbitrary `Object` and interface references, class loading, array literals of the form `T[].class` and reflective member access need manual work.

`isInstance` and `cast` use Jvav runtime type tests for supported concrete values. Testing a raw generic token raises `unsupported_erasure`. Review nullable casts, differences in boxing, erased type arguments, and Java overloads distinguished only by the type token. Canonical names of anonymous classes use an empty string. The builder supports printable strings, integral values, booleans and character literals. Capacity is a byte reservation hint. Length counts UTF-16 code units.

### Netty heap buffers

Keep `j_netty.jvav` beside the Java launcher. The translator copies this adapter into the output when a mapped buffer is used. `io.netty.buffer.ByteBuf` maps to `j_netty.byte_buf`. `Unpooled.buffer` accepts zero, one or two capacity arguments. The single-array overload of `wrappedBuffer` shares the byte vector and `copiedBuffer` copies it. Do not resize a wrapped vector.

- Relative reads consume readable bytes. Relative writes grow a resizable buffer up to its maximum. Indexed access checks capacity and leaves the indices unchanged. The adapter supports signed and unsigned integer reads, three-byte integers, booleans, characters, floating-point bit patterns and selected byte-array and buffer transfers. Primitive access uses big-endian order unless the Java method ends in `LE`.
- Slices share storage with a fixed range. Duplicates have independent cursor positions over the same storage. Retained views increment the shared logical reference count. Copies have independent storage. Failed range checks raise `j_netty.buffer_error.bounds` before advancing a cursor.
- The logical reference count is single-threaded. A final release invalidates access to the bytes, while Jvav handles govern actual memory reclamation. Growth policy, allocation strategy and exception types can differ. Direct and pooled buffers, NIO views, channel operations, pipelines, custom buffer subclasses and cross-thread ownership require manual adaptation.

### Mojang serialization and DataFixerUpper

Keep `j_dfu.jvav` beside the Java launcher. When a translation needs the adapter, Jvavify copies it once to the output root. Include it with the generated sources. The built-in backend uses a tagged in-memory tree with string keys, lists, text, booleans, signed integers and floating-point values. It does not read NBT or implement arbitrary `DynamicOps` backends.

- `Codec<T>` and `MapCodec<T>` become `j_dfu.codec<T>` and `j_dfu.map_codec<T>`. A codec reads or writes one node. A map codec reads an object and writes into a shared record output. Call `codec_value()` to use a map codec as a complete value codec.
- Supported operations include primitive codecs, numeric ranges, UTF-16 string length limits, lists, string-keyed unbounded maps, required and optional fields, unit values, lazy codecs, `xmap`, validation and selected dispatch and alternative overloads. The default discriminator is `type`. Map keys must encode as text. Strict optional fields propagate invalid values and lenient fields treat codec errors as absent. Default fields compare with Jvav equality.
- `RecordCodecBuilder.create` and `mapCodec` recognize a single `instance.group(...).apply(instance, constructor)` expression or a block returning that expression. Each `forGetter` pairs a field with its accessor. The output evaluates the fields and constructor callback once, decodes arguments in field order and writes each getter to the same record. Other applicative expressions may need rewriting.
- `DataResult` supports success, lazy error messages, inspection, mapping and throwing extraction. A failed extraction raises a codec error. Partial results, detailed error accumulation and lifecycle metadata are outside this subset.
- `Dynamic` and `OptionalDynamic` use the same tree with a separate missing tag. Field updates copy the table and share unchanged children. The adapter supports common scalar conversions, field access, replacement, removal and renaming.
- Selected `DSL` factories build template descriptors. Schemas register deferred definitions and recursive names. Call `initialize()` after constructing a schema to run registration. Template metadata does not drive automatic recursive traversal.
- The migration subset handles same-name roots whose entire payload is a dynamic remainder. `DataFix` subclasses can supply a rule with `makeRule()`. The adapter composes sequential rules and applies fixes in increasing schema-key order within the requested version interval. Review every migration against its schema. Nested optics, tagged-choice traversal, type-changing rewrites, the optimizer and general typed storage are outside this subset.

Use `--external-dfu` to request external bindings for the serialization and migration APIs across the whole translation. This implies `--external` and keeps the existing pair and callback mappings. Plain `--external` continues to use the built-in DFU adapter. Choose one representation for all packages that exchange these types. A successful translation only confirms that the emitter handled the source. It does not establish binary compatibility, equivalent migrations or a successful Jvav build.

## What translates

- Ordinary classes, constructors, instance fields, static and instance methods, and calls between source classes. A public constructor consisting solely of matching final-field assignments in declaration order becomes a primary constructor.
- Generic classes, records, interfaces, base types and concrete method templates retain their type arguments. Java's inferred constructor and method arguments become explicit when the compiler exposes the substitutions. Non-static inner classes include the enclosing type arguments. A non-generic companion holds the static members of a generic class so every specialization shares one copy.
- Each wildcard in an ordinary method input such as `List<? extends T>` introduces a separate inferred template argument. A generated conversion constraint checks the direction from the argument to `T` for `extends` and from `T` to the argument for `super`. A local with a wildcard can use the initializer's concrete specialization of the same generic type.
- Expression and block lambdas, static and instance method references, and ordinary constructor references use the functional signature selected by Java. A bound receiver is evaluated when the reference is created. `Runnable`, `Comparator` and `java.util.function` signatures become function types. Calls to their abstract method become direct calls. A source functional interface without parent interfaces gets an adapter that stores the closure and implements the interface.
- Interface bounds use Jvav interface constraints. A translated class used as an upper bound receives a marker interface inherited by its subclasses. Intersection bounds combine the individual tests in a generated concept. A bound on another type parameter uses a conversion requirement. `Number`, `Enum<E>` and `Comparable<? super T>` use numeric, enum and ordering constraints. Review these structural approximations, especially boxed numbers and stateful enums represented by classes. Java `Object` maps to Jvav `object`.
- The emitter can recover concrete type arguments through inherited generic bases for initialized final fields, locals and single-return methods with static dispatch. When a capture has no name, Jvav can deduce a call's template arguments or the result of a single expression. Check overload resolution at these sites.
- A class can extend one translated base and implement multiple translated interfaces. The emitter uses Java symbols to identify overrides even when `@Override` is absent. It preserves abstract methods, virtual dispatch, final overrides, calls to base implementations and leading `super(...)` or `this(...)` constructor delegations. Mutable primitive fields without an initializer receive their Java zero value. Simple `instanceof` checks and reference casts between translated classes and interfaces use `is` and `as`.
- Interfaces can extend other interfaces and contain required and default methods. A separate generated class holds static methods and accessors for constants. A qualified default call such as `Readable.super.read()` becomes `super<Readable>.read()`.
- Records become final classes with private immutable fields and component accessors. Construction follows component order. Compact constructors can normalize parameters before assignment. Explicit accessors take precedence over generated ones.
- Simple enums become Jvav enums. Enums with state or methods become final classes with a shared instance for each constant. Both forms support Java's `name()`, zero-based `ordinal()`, `values()` and `valueOf(String)`. Each call to `values()` returns a fresh vector in declaration order. Lookup compares original Java names and throws mapped Java exception codes for null or unknown names. Exhaustive switch expressions over stateful enums use the last branch as the fallback after Java analysis.
- Reference comparisons use class identity for compatible translated handles. Cross-type comparisons check the runtime type before casting. Nullable references are evaluated once in source order. Primitive comparisons with a boxed operand use the unboxed representation. Two boxed references, Java strings, and pairs of interface references without a concrete class witness cannot generally preserve Java identity.
- Static fields use one file-local binding per declaring type and field. Other files use generated static getters and, for mutable fields, setters. Primitive static fields without initializers receive their Java zero value. The translator uses the Java compiler's value for constant fields and keeps nontrivial initializers inside the declaring class so they can access private members.
- Static member classes and inner classes become top-level classes with names derived from their enclosing types. Inner classes take an extra first argument for the enclosing instance. Private members grant access to the other classes in the same nest through `friend`. Named local classes are unsupported. See the anonymous class rules above. Java identifiers containing `$` use the reserved `j_dollar_` prefix with escapes for dollar signs and underscores.
- Source annotation declarations with primitive or string elements become `annotation struct` declarations. The translator preserves named arguments and defaults. Annotations from external libraries become repeatable `j_java_annotation` metadata containing the qualified name and Java annotation text. The first file that needs this metadata defines its schema for the package. Local variable annotations survive as comments.
- Primitive arithmetic, comparisons, casts, bit operations, signed and unsigned shifts, branches, while loops and single-counter for loops. String concatenation with strings, booleans, supported integers, UUIDs and paths uses `std.io.format`.
- Locals can be initialized later, including blank `final` locals. After javac checks definite assignment, the emitter reserves mutable storage with a primitive zero value or an empty optional reference. Reassigned parameters use local copies based on symbol identity. Mutating an array element or object member leaves the parameter binding alone. Local assignments, compound assignments and prefix and postfix updates can also produce expression values. Review implicit numeric narrowing and updates to fields and array elements inside expressions.
- Arrow-style switch statements and expressions become `match`. Constant labels, type bindings, type guards and explicit null labels on optional subjects are supported. Pattern expressions require a fallback. An expression block can end in a single `yield`. Fallthrough and breaks targeting a switch are unsupported.
- Type patterns support standalone Boolean expressions, `if`, `while`, ternary arms, short-circuit `&&` chains and negated patterns in `||` chains. Each reached subject is evaluated once. A guard that exits immediately can make a successful binding available to later statements. Review complex mixed Boolean flow, reassigned bindings and generic tests. Jvav keeps runtime type arguments where Java may erase them. Flat record patterns call accessors in order. Nested, narrowing and guarded record patterns require manual conversion.
- Selected `java.lang.Math` methods including `sqrt`, `abs`, `min` and `max`. Floating-point extrema account for NaN and signed zero. `System.out.print` and `println` support integers, booleans, strings, UUIDs and paths. A single public static `main(String[])` can become the entry point if its argument is unused.

For example, a Java method returning `Math.sqrt(x * x + y * y + z * z)` becomes the following method in a file importing `std.math`.

```jvav
fun length(): double = sqrt(x * x + y * y + z * z)
```

## Collections and callbacks

The translator selects mappings by fully qualified Java symbols. Boxed primitives use their corresponding Jvav value types.

| Java | Jvav |
| --- | --- |
| `List`, `ArrayList` | `vector` |
| `Set`, `HashSet`, `EnumSet` | `hash_set` |
| `SortedSet`, `NavigableSet`, `TreeSet` | `set` |
| `Map`, `HashMap`, `EnumMap` | `hash_map` |
| `SortedMap`, `NavigableMap`, `TreeMap` | `map` |
| `Queue`, `Deque`, `ArrayDeque` | `deque` |
| `Iterable`, `Collection` as method inputs | Inferred range constrained by `iterable`, with `sized` for collections |
| `Map.Entry<K, V>` | `pair<K, V>` with read-only key and value access |
| `Iterator<T>` | Shared forward cursor with `has_next` and `next` |
| `T[]` | `vector<T>` for shared mutable indexing |
| `Optional<T>` | `T?` |

Supported operations include enhanced `for`, `forEach`, size and emptiness checks, indexed list access, selected insertions and removals, deque operations and map lookups with a default. For instance, `list.add(x)` appends and yields `true`, while `set.add(x)` returns the result of insertion. The two `List.remove` overloads differ. The index overload calls `remove_at`. The value overload looks for the first match and reports whether it was removed.

Keep `j_ranges.jvav` beside the launcher. Map `keySet`, `values` and `entrySet` retain their backing map and start a fresh traversal each time. A previously returned pair is a snapshot. Updating entries with `setValue` requires manual conversion. A vector `subList` retains the parent and its revision. Indexing and structural changes through the slice use the parent storage. An unexpected revision change invalidates the slice. Prefer inferred locals for views. Review nested slices and passing a view through a concrete list or set signature.

Selected collection constructors and `copyOf` copy elements into independent containers. A `Collection` or `Iterable` field or return can use a traversal that retains its source and hides the iterator type. Its size may require a full traversal. Check structural mutations through erased ranges and conversions at generic or virtual call boundaries.

Review these assumptions before using the generated code.

- A direct null check on `map.get(key)` tests the optional result. Immediate member access unwraps it. The single-key `remove`, `put` and `putIfAbsent` expressions save the previous value. `computeIfAbsent` expects a non-null result. Null keys, null values, concurrent modification and reentrant map updates need review.
- Array literals, primitive arrays with a runtime length, indexed reads and writes, `length` and enhanced loops use the vector representation. Negative allocation lengths throw `j_array_error.negative_length`. Calls pack trailing variable arguments into a vector or forward an array already assignable to the formal array type. A vector can grow and does not enforce Java array covariance or runtime store checks. Reference arrays with implicit null elements and multidimensional allocation by sizes require manual conversion.
- Empty and singleton factories and `List.of`, `Set.of` and `Map.of` construct mutable containers. Java immutability, duplicate rejection, comparator behavior, hashing, iteration order and exception types are not reproduced. Review assignments between different concrete collection implementations.
- Function arguments such as `Consumer<? super T>` and results such as `Supplier<? extends T>` use the bound at the call boundary. Check capture lifetimes, overloads and numeric adaptations. Generic functional methods and variable-arity references are unsupported. Array constructor references are recognized for stream output.
- Wildcards in range parameters constrain the iterator's element type. For fixed signatures, fields, bounds and results, a translated generic class or interface can implement a generated view. An upper bound becomes an `out` parameter, a lower bound becomes an `in` parameter and an unbounded position is hidden. For example, a view of `Box<? extends Animal>` can expose `T get()` but cannot expose `void set(T value)`.
- Views expose directly declared public instance methods with supported variance-safe signatures. Fields, inherited members, nested invariant uses of a hidden parameter and generic methods require separate handling. External views require matching bindings. Some wildcard containers, captured results and changes of specialization after local inference still require manual conversion.

## Sequential streams

The emitter uses `std.collections.sequence` for lazy pipelines. Sources include collection and optional streams, `Arrays.stream(array)`, `Stream.of`, `Stream.empty`, concatenation and open-ended `generate` and `iterate` sources. Both integer widths support half-open and closed ranges. A closed interval stops before incrementing its maximum endpoint. `ofNullable` emits zero or one item. Array slices use a checked half-open range. For example, `items.stream().filter(keep).limit(5).toList()` becomes a sequence with `filter`, `take` and a final `to_vector`.

| Java operation | Jvav operation |
| --- | --- |
| `map`, primitive maps, `flatMap` | `map`, `flat_map` |
| `filter`, `distinct`, natural `sorted` | `filter`, `distinct`, `sorted` |
| `limit`, `skip`, `takeWhile`, `dropWhile` | `take`, `drop`, `take_while`, `drop_while` |
| `findFirst`, sequential `findAny` | `element_at(0)` |
| `anyMatch`, `allMatch`, `noneMatch` | `any`, `all`, `none` |
| `reduce`, `sum`, `count`, `forEachOrdered` | `reduce` or `fold`, `fold`, `count`, `for_each` |
| `toList`, selected list and set collectors | `to_vector`, `to<hash_set>` |

Additional operations include lazy `peek`, stable comparator sorting, primitive widening, `min`, `max`, `average`, `toArray` and `toArray(T[]::new)`. Selected `Collectors` factories support joining, grouping by one classifier, key and value mapping with optional duplicate merging, collection constructors, counting, numeric sums and averages, extrema and reductions. The two-mapper `toMap` raises `duplicate_key` on repeated keys.

Stream fields and fixed return types can use an erased cursor factory. Opening a traversal obtains an independent cursor without first buffering all input. Sorting buffers at the first request for an element. Parallel execution, resource-backed stream closing, custom collectors, general downstream collector composition and arbitrary array factories require manual handling. Jvav sequences can be traversed repeatedly. Review Java single-use assumptions, changes to the source during traversal, floating-point reductions and collection mutability.

## Missing values and exceptions

The translator follows explicit null assignments, null checks, declaration-level `@Nullable`, uninitialized mutable reference fields and selected nullable library results through direct assignments, returns and calls across the input files. It uses `T?` for declarations that can receive null and `!!` when a value is required. Review the inferred types around overrides, record components, callbacks, generic arguments and collection elements. This analysis does not infer arbitrary library contracts or distinguish every path through a method.

`Optional.empty`, `of`, `ofNullable`, presence checks, `get`, `map`, `flatMap`, `filter`, `ifPresent` and selected fallback operations use optional values. `orElse` evaluates its fallback eagerly. `orElseGet` evaluates the supplier expression once and calls it only on absence. A constructor reference or direct constructor lambda in `orElseThrow` raises its mapped code only on absence. Ordinary empty unwraps use Jvav's check exception.

A Java `throws` clause is retained as a comment while Jvav infers effects from the body. Direct throws of supported Java platform exceptions share an enumeration in `j_java_errors.jvav`. Typed catches expand known subtypes in source order, including multi-catch alternatives. A handler can rethrow the caught code. Only translated exception codes participate in this dispatch. A broad Java handler will not intercept unrelated native checks.

The emitter evaluates a string message for its side effects. The code carries no message, cause, exception object or stack. Uses of the caught object other than rethrow and custom exception construction require manual conversion.

### Resource cleanup

`AutoCloseable` and `java.io.Closeable` share an interface in `j_cleanup.jvav`. A concrete resource still needs a translated implementation or a binding for its type and `close()`. A try-with-resources statement acquires each resource once and closes non-null resources in reverse order, including when a later acquisition fails. It also accepts an existing effectively final resource.

On a normal exit, the first close failure propagates. While an exception is pending, a guard attempts each remaining close and discards secondary failures. No suppressed-exception list is retained. Return expressions are saved before cleanup. The emitter routes returns and supported loop exits through the resource guards before the Java handlers and `finally` block. A value return across cleanup inside a lambda is unsupported.

`finally` runs on normal exits and on failure. Mapped Java exception codes propagate through cleanup unless the final block overrides the exit. An unrelated native failure crossing `finally` becomes `j_cleanup.failure.native_error` because the catch-all handler cannot rethrow an untyped value.

## Review the result

This is a migration prototype. Review numeric conversions, overflow, object lifetime, visibility, overload resolution and identifier collisions before relying on the output. Java comments and package-private access rules are not preserved. Flattening a private member class can widen the visibility of its type. The same subset applies inside member classes. Most Java library calls are outside the supported subset.

Generic methods use static dispatch in Jvav. Generic constructors, abstract or overriding generic methods and raw generic types are outside this subset. Review Java boxing, reference identity and erased type checks when replacing Java types with Jvav templates. A translated reference to another source type still requires that type's implementation to translate successfully.

Include the source packages of base types. Review Java field hiding, access through protected members, casts that can fail and virtual calls during construction. Jvav limits dispatch during construction to the layer being initialized. Sealed hierarchies, subclasses of inner classes, private interface instance methods and per-constant enum class bodies are unsupported. The translator does not synthesize Java record implementations of `equals`, `hashCode` or `toString`.

Jvav file initialization does not reproduce Java's lazy, synchronized class initialization. Review initialization order and cycles. Static initializer blocks, volatile fields and static access through an instance are unsupported. Annotation metadata does not reproduce Java processors, runtime reflection or platform filtering. Package annotations and type-use annotations are outside the supported declaration model.
