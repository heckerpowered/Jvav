# 协程和生成器

[English](coroutines.md)

导入 `std.coroutine`。在顶层函数中，单独写 `yield` 把控制权交回调用者，写 `yield value` 把下一个元素交给迭代器。两种函数都在调用时保存参数，首次推进时才执行函数体。它们在调用者的线程上运行，无需事件循环。

## 手动推进协程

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

前两次 `resume()` 分别在两个 `yield` 处暂停。第三次恢复后，函数返回 `42`，程序以此作为退出码。没有返回值的协程写成 `coroutine<void>`，可以用 `return` 或执行到函数末尾结束。

- `suspended()` 表示可以调用 `resume()`，包括首次启动前。`running()` 表示正在执行。`done()` 表示已经返回、失败或关闭。
- 函数正常结束后可多次读取 `result()`。未捕获的异常在推进到该处的 `resume()` 抛出，之后读取 `result()` 会再次抛出。
- 复制句柄会共享进度。`close()` 会释放协程帧和结果，所有副本都能观察到关闭，重复关闭无副作用。禁止重入、恢复已结束的协程、关闭正在执行的协程，以及在完成前或关闭后读取结果。违反这些条件会终止程序。

## 按需生成元素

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

这里仅生成 `0`、`1`、`2`。也可以直接写 `for (x in numbers(100))`。每次 `iterator()` 都创建独立的遍历，使用同一组初始参数。引用参数所指向的对象仍然共享。复制已经取得的迭代器会共享游标。

`has_next()` 最多预取一个元素，重复检查不会跳过元素。`next()` 取走这个元素，必要时先推进生成器。未捕获的异常在推进时抛出。生成器用空 `return` 或到达函数末尾结束。耗尽或关闭后 `has_next()` 返回假，调用 `next()` 会终止程序。

迭代器可调用 `close()` 提前结束。最后一个句柄释放时也会清理帧内的局部变量、持有的参数和未取走的元素。关闭不会执行 `yield` 之后的普通语句。如果提前退出循环时仍保留迭代器副本，帧会保留到显式关闭或最后一个副本释放。

## 范围

当前使用桌面原生 LLVM 后端的无栈状态机。挂起只能发生在当前函数内。无 `yield` 的普通函数可以直接返回已有句柄。异步函数继续使用 [`async` 和 `await`](async.zh-CN.md)，同一函数内不能混用 `yield` 和 `await`。

参数需能被帧持有，暂不支持借用、裸指针、结构体和定长数组参数。生成器元素和协程结果支持布尔值、最多 64 位的整数、浮点数、枚举和非可选共享引用。异常推导保守地合并相同句柄类型的生产函数可能抛出的异常。
