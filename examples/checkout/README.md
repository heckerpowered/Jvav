# 为什么用了优惠券，反而多付 7.99 元？

[打开完整的三人拼单示例](main.jvav)。商品满 99 元包邮，否则收 8 元运费。门槛看的是**抵扣后的商品金额**。一张券只能整张用掉或留到下次，最多抵完商品款。两种方案同价时保留券。

程序按分计算，在打印小票时换算成元。`main` 里的四笔订单分别落在规则的不同边界上。

| 商品金额 | 券面额 | 不用券应付 | 用券应付 | 选择 | 最终应付 |
| ---: | ---: | ---: | ---: | --- | ---: |
| 99.00 | 0.01 | 99.00 | 106.99 | 留券 | 99.00 |
| 99.00 | 8.00 | 99.00 | 99.00 | 留券 | 99.00 |
| 99.00 | 8.01 | 99.00 | 98.99 | 用券 | 98.99 |
| 105.00 | 6.00 | 105.00 | 99.00 | 用券 | 99.00 |

## 先让编译器找一笔亏钱的订单

在 VS Code 里打开 `main.jvav`，把鼠标放在 `one_cent_savings` 上。源码只写了两份报价相减，悬浮里已经有 `ensures result >= -799 && result <= 1`。负数意味着用券后反而要多付钱。

试着把“用券至少不会亏钱”写成这条契约。

```jvav
fun one_cent_savings(total: cents): int
    ensures result >= 0
    = delivered(total) - with_coupon(total, 1)
```

编译器给出的诊断摘录如下。输入来自对函数的分析，删掉 `main` 里的四笔订单也不影响这个反例。

```text
反例为 one_cent_savings(total = 9900)
delivered 返回 9900
with_coupon 返回 10699
result = -799，不满足 ensures result >= 0
```

撤销这处改动。接下来看 `checkout` 如何保证自己选对了价格。

## 用两种算法描述同一笔账

`savings` 先算实际抵扣额，再减去因失去包邮而新增的运费，最后把负优惠归零。`checkout` 从原价中扣掉这笔净优惠。契约独立计算两份含运费报价，要求结果恰好等于较低的一份。

```jvav
fun checkout(total: cents, face: coupon): cents
    ensures result == min(delivered(total), with_coupon(total, face))
    = delivered(total) - savings(total, face)
```

如果只写 `ensures result <= delivered(total)`，直接返回零也满足条件。这里的等式同时排除了多收和少收。商品金额有 1,000,001 种取值，券面额有 5,001 种取值，两者都包含零。证明覆盖全部 **5,001,005,001 种组合**。平价留券的决定见 `print_quote` 里的 `saved == 0` 分支。

在函数内运行 **Jvav: Analyze Function** 可以看到完整报告。也可以在仓库根目录使用本地编译器，已安装工具链时把 `build/managed/project` 换成 `mamba`。

```sh
build/managed/project --locale zh-CN --analyze checkout examples/checkout/main.jvav
build/managed/project --locale zh-CN --analyze reward_points examples/checkout/main.jvav
```

## 沿着数据流看推导

| 观察位置 | 可以看到什么 |
| --- | --- |
| `line_total` 里的 `price` | 声明类型是 `int64`，当前位置的范围是 `0` 到 `int32.max_value`。先扩大位宽再相乘，允许的输入都不会溢出。 |
| `normalize_coupon` 的分析报告 | 重复处理同一张券，结果不变。输入面额上升，处理后的面额不会下降。 |
| `remaining` 的签名 | 只写了 `requires used <= total`，编译器还能推出 `result + used == total`。 |
| `shipping_fee` 的签名 | 悬浮显示 `ensures result == (net >= 9900 ? 0 : 800)`。完整报告还会列出 `(result == 0) == (net >= 9900)`，所以 `free_shipping_gap` 走到最后一行时，能确定 `net < 9900`。 |
| `savings` 的签名 | 没写后置条件也能推出 `result <= face` 和 `result <= total`。实际抵扣额取两者中较小的一个，抵扣后运费只可能增加或保持不变。调用方也能用这两个上界。 |
| `print_quote` 中的 `fee` | 判断前是 `0` 或 `800`。两个分支里的 `print_amount` 调用分别能看到 `fee = 0` 和 `fee = 800`。 |
| `reward_points` 的分析报告 | 在循环头，`points == i * (i - 1) / 2`。循环恰好执行 `quantity` 次，最终积分为 `quantity * (quantity - 1) / 2`。公式按数学整数理解。 |

## 每个人都付得合理，合计仍可能少一分

第三笔订单应付 98.99 元。三个人分别付 33.00、33.00、32.99 元。`member_share` 要求每个人的份额位于平均值向下和向上取整的两个端点之间，`collected` 另行要求三笔合计恰好等于应付金额。

把 `member_share` 里的 `if (index < extra)` 改成 `if (index == 0 && extra > 0)`，让第一个人独自多付一分。这仍然满足每个人的上下界，但当余数为 2 时会少收一分。编译器在 `collected` 找到了一笔反例。

```text
反例为 collected(due = 524288)
member_share 返回 174763
member_share 返回 174762
member_share 返回 174762
result = 524287，不满足 ensures result == due
```

## 比较重构前后

先把文件恢复到原版并保存。下面两次改动各自从原版开始。在未保存的函数内运行 **Jvav: Compare Function with Previous Version**。

* 把 `checkout` 的实现改成 `= min(delivered(total), with_coupon(total, face))`。两个版本接受相同输入，对所有允许的输入都返回相同结果。
* 把 `shipping_fee` 的 `net >= 9900` 改成 `net > 9900`。两份代码都能单独通过检查，比较时会得到 `net = 9900`，旧版返回 0，新版返回 800。

这些结论针对上面的整数函数及其输入范围。命令的退出码、证明范围和分析预算见[函数分析文档](../../docs/analysis.md)。
