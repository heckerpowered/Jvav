# Compile-time annotations

[简体中文](annotations.zh-CN.md)

An annotation attaches a typed constant to a declaration. The following program finds functions marked with `[test]` and calls them. The names `test`, `timeout` and `tag` are defined by the program. A timeout only has an effect if code reads and enforces it.

```jvav
annotation struct test()
annotation struct timeout(val milliseconds: int)
[repeatable]
annotation struct tag(val name: string)

[test, timeout(1000)]
[tag("math"), tag("fast")]
fun addition(): int = 2 + 2

fun main(): int {
    var result = 0
    for constexpr (fn in current_package.functions) {
        if constexpr (fn.annotations.has<test>()) {
            constexpr val limit = fn.annotations.get<timeout>()
            if constexpr (limit.milliseconds == 1000) result += fn.invoke()
            for constexpr (label in fn.annotations.get_all<tag>()) {
                if constexpr (label.name == "fast") result += 1
            }
        }
    }
    return result - 5
}
```

The program returns zero. The compiler selects `addition` and skips `main`. The call contributes four and the `"fast"` tag contributes one. Every function selected by this loop needs exactly one `timeout` and must support the call used in the loop.

## Declare and apply annotations

Use `annotation struct` with a primary constructor. The declaration accepts public `val` fields, with no type parameters or body. Use `()` to declare a marker. Arguments must be compile-time constants. Positional arguments, named arguments and defaults follow the usual constructor rules.

```jvav
annotation struct route(val path: string, val method: string = "GET")
annotation struct body()

[route("/demo")]
class demo {
    [route(method: "POST", path: "/upload")]
    fun post([body] value: int): int = value
}
```

Here `typeof(demo).annotations.get<route>().method` is `"GET"`. The method has its own `"POST"` annotation. Iterate over `typeof(demo).methods` and then each method's `.parameters` to find `[body]`.

Put brackets before a declaration or parameter. A group can contain several annotations. Successive groups preserve source order. Applying the same type twice to one declaration is an error unless the annotation type carries `[repeatable]`. Use a qualified type name to distinguish annotations with the same short name.

## Query annotations

Types, fields, methods, constructors, parameters and top-level functions expose `.annotations` through compile-time reflection.

| Expression | Result |
| --- | --- |
| `annotations.length` | Number of occurrences across all types |
| `annotations.has<T>()` | Whether any occurrence has type `T` |
| `annotations.get<T>()` | A constant of type `T`. Zero or multiple matches cause a compile-time error |
| `annotations.get_all<T>()` | All matches in source order, possibly empty. Iterate with `for constexpr` |

Use `if constexpr` to guard a query or call that only applies to some declarations. `current_package.functions` includes ordinary top-level function definitions in the current module, including private functions in the querying file. It skips private functions in other files, generic functions, extension methods, operators and external declarations.

Mamba resolves the metadata at compile time. The program can use the resulting values in ordinary expressions. There is no runtime registry. To run tests automatically, import the standard annotations from `std.testing` and use [`lakers test`](kdj.md#run-tests).
