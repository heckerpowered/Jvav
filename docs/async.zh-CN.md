# 异步函数

[English](async.md)

导入 `std.async` 后，用 `async fun` 声明顶层异步函数。调用函数会立即开始执行，返回的 `awaitable<T>` 表示这一次调用的结果。函数体用 `return` 返回 `T`。省略返回类型时，返回类型为 `awaitable<void>`。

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

两次调用都在 `main` 挂起前启动计时。即使 `b` 先完成，程序也会输出 `40 1`。如果先写 `val a = await load(40)`，下一行才调用 `load(1)`，两次等待就会依次发生。

## 执行与恢复

- 只能在异步函数内使用 `await`。结果已经就绪时，当前函数继续执行。否则，函数保存局部状态并将控制权交还调用方，结果就绪后再恢复。多次等待同一个值会读取同一次调用的结果或异常。
- `sleep(milliseconds: int)` 按单调时钟计时。非正数立即完成。正数表示毫秒数，实际恢复时间还取决于系统计时精度和其他任务。
- 无参数的 `async fun main()` 驱动单线程事件循环直到自身完成，正常退出码为零。需要指定退出码时，声明 `async fun main(): awaitable<int>` 并返回整数。同步入口不会驱动事件循环。退出前请等待所有需要完成的任务。
- 耗时的同步工作会阻塞同一线程上的其他任务。定时器到期后也要等当前函数交还控制权才能恢复执行。

## 合并结果与异常

`when_all` 接受一个或多个同类型的等待值。对于 `awaitable<T>`，等待合并结果得到按参数顺序排列的 `vector<T>`。对于 `awaitable<void>`，可直接写 `await when_all(sleep(2), sleep(3))`。

异步函数体抛出的异常会保存在返回值中，即使异常发生在第一次挂起之前。用 `try` 和 `catch` 包住 `await` 来处理异常。调用前对实参求值产生的异常仍在调用处抛出。`when_all` 等到全部输入完成，再按参数顺序传播第一个失败。编译器无法确定等待值来源时，会保守地合并返回同类型等待值的异步函数可能抛出的异常。

## 第一阶段范围

面向桌面系统的原生 LLVM 后端。参数需要能由异步函数持有，暂不支持借用参数、裸指针、结构体和定长数组参数。结果支持 `void`、布尔值、最多 64 位的整数、浮点数、枚举和非可选的共享引用，例如 `string`。暂不支持自定义等待类型、取消或多线程调度。
