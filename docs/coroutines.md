# Coroutines and generators

[简体中文](coroutines.zh-CN.md)

Import `std.coroutine`. In a top-level function, `yield` gives control back to the caller and `yield value` supplies the next element to an iterator. Both forms capture their arguments at the call site and start executing on the first advance. They run on the caller's thread without an event loop.

## Drive a coroutine

```jvav
import std.coroutine

fun compute(n: int): coroutine<int> {
    var value = n
    yield
    value += 2
    yield
    return value
}

fun main(): int {
    val task = compute(40)
    while (!task.done()) task.resume()
    return task.result()
}
```

The first two calls to `resume()` stop at the two yields. The third completes the function with `42`, which becomes the process exit code. Use `coroutine<void>` for a computation without a result. It can end with a bare `return` or fall through.

- `suspended()` means the coroutine can be resumed, including before its first instruction. `running()` reports active execution. `done()` covers completion, failure and closure.
- After success, `result()` can be read repeatedly. An uncaught exception escapes the call to `resume()` that encountered it. Calling `result()` then rethrows it.
- Copies share progress. Calling `close()` releases the frame and result for all copies. Repeated closes are harmless. Reentry, resuming a finished coroutine, closing a running coroutine and reading a result before completion or after closure terminate the program.

## Generate values on demand

```jvav
import std.coroutine
import std.sequence

fun numbers(n: int): generator<int> {
    var i = 0
    while (i < n) {
        yield i
        i += 1
    }
}

fun main(): int {
    var sum = 0
    for (x in numbers(100).as_sequence().take(3)) sum += x
    return sum
}
```

Only `0`, `1` and `2` are generated here. You can also use `for (x in numbers(100))` directly. Each `iterator()` starts an independent traversal with the original arguments. Objects passed by shared reference remain shared. Copies of an iterator share its position.

Calling `has_next()` buffers at most one element. Repeated checks preserve it. Calling `next()` consumes it, advancing first if necessary. An uncaught exception escapes the operation that advances the iterator. A bare `return` or the end of the function ends iteration. After exhaustion or closure, `has_next()` returns false and `next()` terminates the program.

Call `close()` on an iterator to stop early. Releasing the last handle also drops the frame's locals, captured arguments and any buffered element. Closing skips ordinary statements after the yield. If you keep another copy of the iterator when breaking out of a loop, the frame stays alive until you close it or release the last copy.

## Scope

The desktop native LLVM backend implements stackless suspension within the current function. Ordinary functions without a yield can forward existing handles. [Async functions](async.md) continue to use `async` and `await`. A single function cannot combine `yield` and `await`.

The frame must be able to own its arguments. Borrowed parameters, raw pointers, structs and fixed arrays are currently unsupported as parameters. Generator elements and coroutine results can be booleans, integers up to 64 bits, floating-point values, enums or non-optional shared references. Exception inference conservatively combines the effects of producers of the same handle type.
