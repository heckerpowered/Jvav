# Mamba 能从循环里认出什么？

在 VS Code 里打开下表中的文件，把鼠标放在函数名上。把光标放进函数体，运行 **Jvav: Analyze Function** 可以查看完整报告。用 **重构** 查看通过验证的改写建议。

| 文件 | 可以试的函数 | 观察重点 |
| --- | --- | --- |
| [floor_sum.jvav](floor_sum.jvav) | `wtf` | 整除求和如何给出最大公约数，为什么是线性时间 |
| [last_batch.jvav](last_batch.jvav) | `last_batch` | 条件交换和补码加法怎样保持公因数不变 |
| [bit_reductions.jvav](bit_reductions.jvav) | `tickets`、`streak`、`alignment` | 前两个函数都数二进制中的 1，迭代次数不同。最后一个数末尾的零，输入为 0 时直接返回 64 |
| [recurrences.jvav](recurrences.jvav) | `handoff`、`relay`、`packets`、`offsets` | 更新顺序、初始值和每轮额外加一分别会改变什么 |
| [operations.jvav](operations.jvav) | `merged`、`common`、`complement` | 结合律、交换律、幂等性，以及取反前后两种运算的关系 |
| [composition.jvav](composition.jvav) | `small`、`large`、`twice` | 合并优惠券的范围限制，消除重复归一化 |
| [state.jvav](state.jvav) | `batch`、`twice` | 修改同一对象时，哪些重复调用可以消除 |

在仓库根目录也可以用命令行查询单个函数。

```sh
bin/mamba --locale zh-CN --analyze wtf examples/discovery/floor_sum.jvav
bin/mamba --locale zh-CN --analyze handoff examples/discovery/recurrences.jvav
```

## 为什么整数除法能算出最大公约数？

设 `a > 0`、`b > 0`，记 `g = gcd(a, b)`。把第 `i` 项和第 `a - i` 项配对，两项的整数商之和通常为 `b - 1`。如果 `i * b` 刚好能被 `a` 整除，两项之和就多出 1。

例如 `a = 12`、`b = 8`。每次加 8 再对 12 取余，得到 `0 → 8 → 4 → 0`。在有限加法循环群 ℤ/12ℤ 中，元素 [8] 的阶为 3，生成的循环子群是 {[0], [4], [8]}。从 1 到 11 恰有 3 个下标回到 0，分别是 3、6、9。

一般地，[b] 的阶为 `a / g`，所以从 1 到 `a - 1` 有 `g - 1` 个这样的下标。把循环中的和记为 `s`，配对把每项算了两次。

```text
2 * s = (a - 1) * (b - 1) + g - 1
2 * s = 11 * 7 + 3 = 80
result = 80 - 77 + 1 = 4
```

任一参数为零时函数直接返回另一个参数。模数为零时不使用循环群公式。两个参数均为正时，原循环执行 `a - 1` 次。即便认出了最大公约数，原实现的最坏时间仍是 `Θ(a)`。在重构菜单里可以选择用辗转相除法替换。把条件改成 `i <= x`，多算的最后一项会破坏原等式，重构建议也会消失。

## 换一种写法，还是同一条数列吗？

`handoff` 先做加法，再借助新值减回旧值。`relay` 使用临时变量。将每轮更新写成两个旧变量的表达式可以得到两种变换。

```text
handoff   (x, y) → (x + y, x)
relay     (x, y) → (y, x + y)
```

二者返回的第一个分量都从 0、1 开始，此后每项都是前两项之和。结果为 `Fibonacci(n) mod 2^64`。超过 `uint64` 范围后仍按机器整数规则计算。`packets` 的前两项是 2、1，得到 Lucas 数列。`offsets` 每轮多加了 1，报告会保留这项差异。

## 为什么有的调用不能合并？

`small` 中两张券各不超过 2500，合计一定在面额上限 5000 以内。把两次扣减合成 `take(total, a + b)` 仍然合法。`large` 允许两张 5000 的券，合并后的参数可能超出允许范围。要看运费怎样破坏优惠的单调性，可以继续读[三人拼单示例](../checkout/README.md)。

`batch` 中重复关闭账户不会改变最终字段值，中间的清零操作也不会重新启用账户。`state.jvav` 里的 `twice` 则会打印两次消息。即使账户状态相同，两条消息仍然可见，因此编辑器会保留两次调用。
