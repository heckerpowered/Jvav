# 编译期注解

[English](annotations.md)

注解给声明附加一个有类型的常量。下面的程序会找出标有 `[test]` 的函数并调用它们。`test`、`timeout` 和 `tag` 都由程序自己定义。要让超时生效，还需要调用方读取时间并执行超时逻辑。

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

程序返回零。编译器选中 `addition`，跳过 `main`。调用 `addition` 得到 4，匹配到 `"fast"` 再加 1。这个循环要求每个被选中的函数都恰好有一个 `timeout`，而且支持循环里的调用方式。

## 声明和使用

用 `annotation struct` 和主构造函数声明注解。字段必须是公开的 `val`，不能声明类型参数或结构体主体。没有字段的标记注解用 `()` 声明。实参必须是编译期常量，位置参数、命名参数和默认值沿用构造函数的规则。

```jvav
annotation struct route(val path: string, val method: string = "GET")
annotation struct body()

[route("/demo")]
class demo {
    [route(method: "POST", path: "/upload")]
    fun post([body] value: int): int = value
}
```

这里 `typeof(demo).annotations.get<route>().method` 的值为 `"GET"`。方法有自己独立的路由注解，值为 `"POST"`。遍历 `typeof(demo).methods`，再遍历各方法的 `.parameters`，就能找到标有 `[body]` 的参数。

把方括号写在声明或参数前面。一对方括号可以放多个注解，连续多组按源码顺序排列。默认情况下，同一声明上重复使用同一种注解会报错。在注解类型上标记 `[repeatable]` 即可允许重复。不同命名空间有同名注解时，可以用限定名区分。

## 查询注解

通过编译期反射取得类型、字段、方法、构造函数、参数或顶层函数后，用 `.annotations` 访问其注解。

| 表达式 | 结果 |
| --- | --- |
| `annotations.length` | 所有类型的注解总数，重复项分别计数 |
| `annotations.has<T>()` | 是否存在类型为 `T` 的注解 |
| `annotations.get<T>()` | 类型为 `T` 的常量。没有匹配项或匹配多项时编译报错 |
| `annotations.get_all<T>()` | 按源码顺序排列的所有匹配项，允许为空，可用 `for constexpr` 遍历 |

如果只有部分声明适合某种查询或调用，用 `if constexpr` 筛选。`current_package.functions` 枚举当前模块的普通顶层函数定义，包括当前文件的私有函数。它会跳过其他文件的私有函数、泛型函数、扩展方法、运算符和外部声明。

Mamba 在编译期解析元数据，得到的值可以用于普通表达式。当前没有运行时注解注册表。

## 使用 Lakers 运行测试

在应用或库的 `src/` 目录下新建文件，例如 `src/math_tests.jvav`。使用 [`std.testing`](../src/stdlib/testing/testing.jvav) 中的注解。本文开头自行声明的同名注解不会被 Lakers 识别。

```jvav
import std.testing

[test]
fun addition() {
    assert_equals(4, 2 + 2)
}

[test, timeout(1000)]
fun positive() {
    assert_true(3 > 0)
}

[test, ignore("等待样本数据")]
fun pending() {
    fail()
}
```

| 命令 | 行为 |
| --- | --- |
| `lakers test` | 编译一次，按源码顺序为每个未跳过的测试单独启动进程 |
| `lakers test --list` | 列出测试名，包括已跳过的测试。仍会解析依赖和处理构建脚本，不启动测试程序 |
| `lakers test addition` | 按包含命名空间的完整名称做区分大小写的子串匹配，没有匹配项时报错 |
| `lakers test --release` | 启用优化，保留所有测试断言 |

筛选词可与 `--list`、`--release`、`--locked` 和 `--offline` 组合使用。测试在本机运行。Lakers 只发现根项目中无参数、返回 `void` 的安全非泛型顶层函数，包括私有函数。请保留应用的 `main` 作为普通入口。测试可调用依赖库，依赖库自己的测试不会一起运行。

断言包括 `assert_true(condition)`、`assert_false(condition)`、`assert_equals(expected, actual)`、`assert_not_equals(expected, actual)` 和 `fail()`。断言失败会抛出 `assertion_error`。未捕获的异常、非零退出码、坠机或超时都会使当前测试失败，后续测试继续执行。超时按正整数毫秒计算，包含进程启动时间，默认不限时。`[ignore]` 会跳过整个进程的启动。

每个测试都以项目根目录为工作目录，独立初始化全局变量，共享文件系统和外部服务。测试构建使用独立入口，保留普通构建产物。普通构建仍会编译 `src/` 中的测试声明。全部通过或没有测试时退出码为 0，测试或构建失败为 1，命令用法错误为 2。
