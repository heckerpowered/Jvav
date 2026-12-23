# Async functions

[简体中文](async.zh-CN.md)

Import `std.async` and declare a top-level function with `async fun`. Calling it starts the body immediately and gives the caller an `awaitable<T>` for that invocation. Inside the body, return a value of type `T`. Omitting the return type means `awaitable<void>`.

```jvav
import std.async
import std.collections
import std.io

async fun load(n: int): awaitable<int> {
    await sleep(n)
    return n
}

async fun main() {
    val a = load(40)
    val b = load(1)
    val results = await when_all(a, b)
    println(results[0], " ", results[1])
}
```

Both timers start before `main` suspends. The program prints `40 1` even if `b` finishes first. Writing `val a = await load(40)` before calling `load(1)` would make the delays sequential.

## Execution and resumption

- Use `await` inside an async function. If the result is ready, execution continues immediately. Otherwise the function saves its locals, returns control to its caller and resumes once the result is ready. Repeated awaits of the same handle observe the same result or exception.
- `sleep(milliseconds: int)` uses a monotonic clock. A nonpositive delay completes synchronously. For positive delays, timer resolution and other work can delay resumption beyond the requested number of milliseconds.
- A parameterless `async fun main()` runs the single-threaded event loop until it completes and exits with zero on success. To choose an exit code, declare `async fun main(): awaitable<int>` and return an integer. A synchronous entry point does not run the loop. Await any work that must finish before exit.
- Blocking calls and CPU-intensive work occupy the same thread as other tasks. Even an expired timer must wait until the running function gives up control.

## Joining results and handling errors

Pass one or more handles of the same type to `when_all`. For `awaitable<T>` inputs, awaiting the join gives a `vector<T>` in argument order. For `awaitable<void>` inputs, use a statement such as `await when_all(sleep(2), sleep(3))`.

An exception thrown by an async body is stored in its handle, even before the first suspension. Put `try` and `catch` around the `await` to handle it. Exceptions from evaluating arguments still occur at the call site. A join waits for all inputs and then propagates the first failure in argument order. When the compiler cannot identify the producer of a handle, it conservatively includes exceptions from async functions returning the same handle type.

## Initial scope

Async functions target the native LLVM backend on desktop systems. Parameters must be safe to keep across suspension. Borrowed parameters, raw pointers, structs and fixed arrays are currently unsupported as parameters. Results can be `void`, booleans, integers up to 64 bits, floating-point values, enums or non-optional shared references such as `string`. Custom awaitables, cancellation and multithreaded scheduling are outside this first version.
