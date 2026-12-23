# Jvav 语言设计讨论稿

本文保留 J0001R1 修订时的设计取舍、示例和未决问题。可引用的行为规则见[中文规范](J0001R1-zh-CN.pdf)和[英文规范](J0001R1.pdf)。示例用于解释选择，编译器支持范围以对应目标的实现和[回归用例](../../src/mamba/tests/features/)为准。

- **已确认** 表示讨论中已选定的行为。后文若标有“待定”，该细节仍需讨论。
- **方向** 表示已认可的目标，具体规则或写法尚可调整。
- **迁移** 说明从早期原型切换到现行规则时应检查的代码。

[持有型 object](#object-与运行时类型信息) 暂按双机器字方案试行。[编译期反射](#编译期反射) 已确认成员枚举、描述属性与调用规则。

## 设计原则

**已确认**　设计优先遵循三个原则。

1. **零开销**。以熟练的 C++ 程序员在相同语义和安全保证下手写实现的成本为参照。未使用的能力不应给普通程序增加相应的运行时成本。基本成本模型应在关闭优化时也成立。
2. **符合直觉**。同类操作沿用一致的规则。普通代码的含义应能从声明和使用方式看出。
3. **少操心**。编译器能推导的事实无需程序员重复标注。日常使用无需手动选择存储方式、追踪引用计数或为借用引入中间变量。

**已确认**　先为未优化、可独立编译的代码定义完整语义和可接受的基本成本。语言规定的静态分析可以参与类型检查。可选优化只能在保持可观察行为的前提下降低成本。程序能否通过类型检查、重载决议和运算结果都不能取决于优化器是否成功内联、去虚化或恢复已擦除的具体类型。

程序员表达值、身份、生命周期和访问权限。编译器能确定局部生存期时可使用局部存储，能确定独占时可转移所有权，确有动态共享需求时再引入引用计数。调用方不必手动切换智能指针类型，或为了避免装箱而改写业务逻辑。任何存储选择都要保持可观察的别名关系、地址有效性和析构行为。去虚化、内联和消除临时对象可进一步减少成本。

## 借用与访问权限

对应 `types.access`、`access.view`、`access.param`、`access.param.mut`、`access.owner`、`expr.call`、`storage.access`，以及未决问题 O04、O06、O09。

**已确认的方向**　普通形参默认可省略只读标记。`view` 约束被调方如何使用实参，引用语法描述绑定指向什么。必须分开考虑名字能否重新绑定、能否沿某条路径修改对象、谁负责析构、借用能保留多久。

**已确认**　`view` 的约束只有只读和禁止逃逸，即 `const` 加禁止逃逸。

1. 只读。普通字段不能通过这条路径写入。类型作者可以通过 `mut var` 为指定字段显式保留写权限。
2. 限制逃逸。被调方不能擅自把借用保存到全局、长期字段或逃逸闭包中。允许通过显式声明的借用返回值将借用交还调用方。

**已确认**　保留[现有结构体字段规则](chapters/zh-CN/profile.tex)中的 `mut var` 例外。通过运行时 `val` 绑定、`view` 形参或只读指针访问结构体时，仍可写入可见的 `mut var` 字段。例外仅限该字段，不解除访问控制和禁止逃逸的约束，也不提供线程同步保证。

```jvav
struct counter(var value: int) {
    private mut var reads = 0

    view fun get(): int {
        reads++       // 允许，reads 显式声明为 mut var
        return value  // 普通 var 字段在这里仍然只读
    }
}
```

其他路径仍按原有访问规则判断能否写入。通过 `view` 可以观察到其他路径的合法修改，两次读取结果可能不同。

**已确认**　只规定可观察语义。Mamba 可根据成本选择传值或传址。例如读取 `int` 时可以直接传递寄存器中的值，读取大结构体时可以借用原存储。选择必须保持对象身份、别名写入的可见性、地址和生命周期，以及复制构造和析构的可观察效果。

### 显式返回借用

**已确认**　普通函数、下标和解引用运算符可以显式声明返回只读引用 `ref T` 或可写引用 `mut ref T`。Mamba 追踪结果所借用的存储及其来源，将结果的有效期绑定到相应的实参或接收者。调用结束后，只要借用仍然有效，调用方就可以继续使用它。无需手写生命周期参数。返回借用不能扩大访问权限。

以下示例假设 `items` 非空。`first` 返回首元素的只读引用，取下标时仍会检查当前元素个数。

```jvav
import std.collections

fun first<T>(ref items: vector<T>): ref T {
    return ref items[0]
}

fun bad(): ref int {
    var x = 42
    return ref x  // 编译错误，局部变量的存储在返回时失效
}
```

即使容器仍然存活，扩容使原元素存储失效后也不能继续使用此前返回的元素借用。返回一个独立的 `int` 值则不保留对元素的借用。

### 返回引用的来源

**已确认**　用[静态后置条件](chapters/zh-CN/design.tex) `ensures result from ...` 声明返回引用可能来自哪些形参或接收者。仅在后置条件中紧随 `result`、引出来源时，`from` 才作为上下文关键字。其他位置仍可用作标识符。Mamba 能自动推导来源时可省略这条契约。

| 后置条件 | 允许的来源 |
|---|---|
| `ensures result from items` | 形参 `items` |
| `ensures result from this` | 当前接收者 |
| `ensures result from (a, b)` | `a` 或 `b` 中任意一个 |
| `ensures result from (condition ? a : b)` | 条件为真时只允许 `a`，为假时只允许 `b` |

允许借用指定来源的字段或元素。两个位置上的值相等不足以证明来源相同。以下示例中的第一个 `from` 引出来源，第二个 `from` 是形参名。

```jvav
fun identity<T>(ref from: T): ref T
    ensures result from from
{
    return ref from
}
```

Mamba 在调用处用已知事实排除不可能的来源。若仍有多个可能的来源，使用返回引用时必须保证每个可能的来源都有效。这项检查在编译期完成。

```jvav
fun select<T>(ref a: T, ref b: T, condition: bool): ref T
    ensures result from (condition ? a : b)
{
    if (condition) return ref a
    return ref b
}
```

若调用处能证明 `condition` 为真，调用结束后仅需保证 `a` 所指存储仍然有效。若无法确定条件，则必须同时考虑 `a` 和 `b`。有定义的函数须在每条正常返回路径上证明声明成立。接口实现和重写不得返回契约以外的来源。

### 外部函数的引用来源契约

**已确认**　Jvav 模块接口携带编译器已验证的引用来源信息。调用方可直接使用这些信息，无需重新分析函数体。

对 Mamba 无法检查实现的外部函数，绑定作者负责保证声明的来源契约与实际行为一致。Mamba 按契约追踪返回引用，仍须检查调用所需的其他安全条件。全部条件均能证明时，可在普通代码中调用。缺少必要保证时，调用须在 `unsafe` 中进行。仅进入 `unsafe` 不会让编译器推导出缺失的来源或延长引用的有效期。

```jvav
extern "C" fun find(ref data: buffer, index: int): ref element
    ensures result from data
```

示例只声明借用来源。若外部实现还要求下标有效，绑定须另行声明该前置条件。按照目标 C ABI，`data` 传入存储地址，`find` 返回所选元素的地址。即使 `buffer` 或 `element` 是大型结构体，这里也不传递结构体副本。

**正文**　[外部声明语法](chapters/zh-CN/grammar.tex) 的 `resultSource` 与[借用来源规则](chapters/zh-CN/access.tex) 配合使用。外部调用还应满足[安全前提](chapters/zh-CN/storage.tex)。

### 临时对象的生命周期延长

**已确认**　局部引用直接绑定临时对象时，该对象存活到引用所在作用域结束。通过函数取得临时对象内部的引用时，只要 Mamba 能追踪到该临时对象，也延长其生命周期。程序员无须先为它声明一个局部变量。

```jvav
ref p = point(10, 20)
println(p.x)

// 假设 make_vector() 返回非空容器，first 的引用来源是该容器。
ref element = first(ref make_vector())
println(element)
```

延长的是提供存储的临时对象的生命周期。原有的借用失效规则仍然适用。函数不能把依赖本地临时对象的引用返回给调用方。

```jvav
fun bad(): ref point {
    ref p = point(10, 20)
    return ref p  // 编译错误，临时对象只存活到本函数的局部作用域结束
}
```

### 普通参数与显式 view

**已确认**　普通形参 `x: T` 和显式形参 `x: view T` 都只授予只读访问权限。显式 `view` 额外限制借用逃逸。普通按值形参可接收副本或由调用者显式转移的值。下例中 `data` 最后一次交给 `consume`，此后原绑定失效。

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

| 实参类型 | 普通形参 `x: T` | 显式形参 `x: view T` |
|---|---|---|
| 结构体 | 按值接收，遵循类型的复制或移动规则 | 借用原值，传参本身无需复制 |
| 类 | 接收对象引用，可将引用保存在自有字段中 | 只读借用对象，不能把这份借用转成长期持有的引用 |

两种形参都可以在类型支持时复制出独立值。复制类引用仍指向原对象，不能借此绕过 `view` 的限制。逃逸闭包不得直接保留受限借用。[显式返回借用](#显式返回借用) 服从来源的有效期。只要保持可观察语义，Mamba 可自行选择传值或传址，并省去不必要的引用计数操作。

### 引用声明

**已确认**　局部别名、引用参数、引用返回值和引用字段只使用 `ref` 与 `mut ref`。`ref` 是上下文关键字，不与 `val`、`var` 组合。取消原先讨论的 `T&` 和 `T&&` 类型写法。取地址表达式 `&x` 不受影响。`view` 仍用于声明只读和防逃逸契约。

| 声明 | 读取目标 | 写入目标 | 重新绑定 |
|---|---|---|---|
| `ref r = a` | 允许 | 禁止 | 禁止 |
| `mut ref r = a` | 允许 | 允许 | 禁止 |

两种引用都不取得所有权。建立 `mut ref` 需要来源具有写权限。通过它赋值、复合赋值或自增自减时，操作作用于原存储位置。若该位置存放类引用，赋值会替换原变量持有的对象引用，别名仍指向同一变量。

**已确认**　`mut ref` 声明引用本身具备读写目标的权限，实际使用时仍受当前访问路径限制。`mut var` 则为字段自身声明只读访问的例外。`mut ref` 字段不享有这项例外，通过 `view` 访问它时只能读取目标。

```jvav
var a = 1
var b = 2
ref r = a
r = 10         // 编译错误，只读引用

mut ref x = a
x = b          // 把 b 的值写入 a
x += 1         // a 为 3，b 为 2
x = ref b      // 编译错误，不允许重新绑定

mut ref x = b  // 声明新别名，遮蔽前一个 x
x += 1         // 写入 b
```

只读形参写作 `ref source: T`，可写形参写作 `mut ref target: T`。调用处沿用 `ref` 标记实参。

```jvav
fun replace<T>(mut ref target: T, value: T) {
    target = value
}

var n = 1
replace(ref n, 42)  // n 为 42
```

**暂缓**　将引用类型直接用作模板实参，例如 `Vector<ref Point>`。这不影响 `replace<T>` 的 `mut ref target: T` 或 `first<T>` 的 `ref T` 返回值。两者的模板实参仍是普通类型。

### 引用字段的复制与移动

**已确认**　结构体可以持有 `ref` 和 `mut ref` 字段。字段初始化后固定指向同一位置。默认复制结构体时，副本的引用字段仍指向原目标。`mut ref` 授予写权限，不要求独占。原对象和副本可以通过各自的可写路径修改同一目标，仍须遵守已有的借用冲突规则。

```jvav
struct counter(mut ref value: int)

var n = 0
var a = counter(ref n)
var b = a
a.value++
b.value++
println(n)        // 2
var c = move a    // a 失效，b 和 c 仍引用 n
```

默认移动转移引用关系，源绑定失效。复制或移动引用字段本身不复制目标，也不增加目标的引用计数。持有引用字段的对象析构时不释放被引用的目标。

**方向**　Mamba 按字段追踪借用来源，复制、移动和返回都保留相应的生命周期限制。返回值可以借用调用方提供的存储，不能借用返回时即失效的局部存储。跨模块传递来源信息时复用[返回引用的来源](#返回引用的来源)规则。

### 局部绑定与返回值

**已确认**　`val` 固定绑定所保存的值，`var` 允许替换该值。两者都建立独立绑定。执行 `val b = a` 后，重新给 `a` 赋值不会改变 `b` 保存的值。

| 类型 | `val` 固定的内容 | 通过该绑定可以做什么 |
|---|---|---|
| 基本类型 | 值 | 读取 |
| 结构体 | 结构体的值 | 读取，普通字段不可写 |
| 类 | 当前对象引用 | 在权限允许时修改对象的可变字段、调用可变方法 |
| 指针 | 地址 | 在目标权限允许时写入所指存储 |

这种限制只作用于绑定保存的值。即使结构体本身由 `val` 绑定，它保存的类引用仍可用于修改该对象的可变字段。建立新绑定不能扩大原访问路径的权限，也不能绕过 `view` 的防逃逸约束。

```jvav
class user(val id: int, var name: string)
struct session(val owner: user)

var current = user(1, "Alice")
val saved = session(current)
saved.owner.name = "Bob"       // 两条路径都能看到新名字
current = user(2, "Carol")     // saved.owner 仍指向第一个对象
saved.owner = current          // 编译错误，不能替换 owner

fun inspect(u: view user) {
    val other = u
    other.name = "Bob"         // 编译错误，保留原有只读限制
}
```

**迁移**　早期原型中，`val b = a` 有时会建立存储别名。若 `b` 须跟随 `a` 的重新赋值，改用 `ref b = a`。旧的 `val&` 声明按所需权限改用 `ref` 或 `mut ref`。详见[内存访问说明](../memory-access.zh-CN.md#局部别名和调用借用)。

**正文**　[形参和结果](chapters/zh-CN/profile.tex) 与[借用和所有权](chapters/zh-CN/access.tex) 分别说明传值效果、访问权限和逃逸约束。

## 对象、继承与接口

对应 `temp.interface`、`temp.dynamic`、`temp.class`、`storage.handle`、`storage.access`，以及 O21。

**已确认**

- 取消 `dynamic interface`。普通 `interface` 同时用于显式实现、模板约束和运行时多态。`concept interface` 保留编译期结构匹配。接口支持多继承、默认方法和显式解决冲突，可用 `super<I>` 指定默认实现。
- 首版禁止双向交叉继承。`struct` 只能继承 `struct`，`class` 只能继承 `class`。两者都可以实现同一个 `interface`。
- 类默认允许继承，`final` 禁止继承。至多一个直接基类，可实现多个接口。支持 `abstract class`、`abstract fun` 及 `super` 调用。普通方法默认静态分派，`virtual` 开启虚分派。抽象方法和普通接口中未声明自身模板参数的实例方法隐含虚分派。显式实现与重写使用 `override`，`final override` 禁止继续重写。能证明调用目标唯一时允许去虚化。
- 类型模板可以继承、实现接口和参与运行时多态，允许传递或固定基类模板参数。保留完整实例身份、值模板参数、全特化与偏特化。泛型默认不变，支持 `out` 协变和 `in` 逆变。模板实参本身是接口或基类时仍保留动态分派语义。
- 字段和属性重写暂缓。

```jvav
interface reader<out T> {
    fun read(): T
}

class box<T>(val value: T) : reader<T> {
    override fun read(): T = value
}
```

**方向**　`struct` 和 `class` 尽量共享构造、析构、继承、抽象、重写、访问控制和模板能力。`struct` 具有值语义和确定性生命周期。`class` 具有对象身份，可由编译器按需采用共享所有权。普通结构体保持原生布局，普通非虚继承不应强制增加虚表指针。

**待定**　多态布局、字段偏移和 C ABI 如何衔接？设计时应分别考虑继承关系与所有权转换，避免将首版的继承限制固化到对象布局或调用约定中。

### 重写与变体

**已确认**　泛型默认不变。首版仅普通 `interface` 可声明 `out` 协变和 `in` 逆变，实例间的变体转换要求对应类型实参间存在安全的引用转换。函数类型和虚方法重写均允许参数逆变、返回值协变。

- 重写保持参数个数、顺序和传递方式。参数类型可以放宽，返回类型可以收窄。只考虑安全的子类型转换，排除隐式切片、数值转换和用户定义转换。`mut ref` 可读可写，目标类型必须一致。
- 参数名可以改变。调用点按接收者的静态类型查找声明，完成重载决议、具名实参绑定和默认实参补全。重写继承默认值，不能重新声明默认值。虚分派决定执行哪个实现。
- 重写不能缩小可见范围，须保留 `pure`、`noexcept` 和 `view` 保证，不能扩大可能抛出的异常集合。自动继承原契约，允许放宽前置条件、加强后置条件。Mamba 验证实现满足继承的保证，包括返回借用的来源限制。
- 禁止隐藏同签名的非虚方法。不同签名的重载与继承的重载一起参与查找。

```jvav
class food {}
class meat : food() {}
class vegetable : food() {}

class animal {
    virtual fun eat(portion: meat) {}
    virtual fun eat(greens: vegetable) {}
}

class dog : animal() {
    override fun eat(item: food) {}
}

val d = dog()
val a: animal = d
a.eat(portion: meat())
a.eat(greens: vegetable())
d.eat(item: food())
```

**已确认**　一个 `override` 可以同时重写多个匹配的虚方法，须分别满足每个被重写方法的签名与契约要求。上例三个调用都执行 `dog.eat`，无需按实参的运行时类型重新选择重载。调用约定兼容时，多个虚表槽位可共享同一实现。

**已确认**　含关联类型或 `Self` 的接口可继续用于模板约束。通过运行时接口调用时逐个检查成员。若某次调用依赖未知的具体类型且无法静态验证，则拒绝该调用，其他可验证的成员仍然可用。

**待定**　多个被重写方法的默认实参不一致时，通过派生类型省略实参的调用如何处理？

### 结构体按值转换

**已确认**　禁止隐式对象切片。无论是否有虚方法，都不能仅凭继承关系，将派生结构体隐式复制为只含基类部分的独立值。初始化、赋值、按值传参和按值返回遵循同一规则。需要独立的基类值时，可显式调用基类复制构造函数，仍须满足可访问性和可复制性要求。

```jvav
struct point2d(val x: int, val y: int)
struct point3d(x: int, y: int, val z: int) : point2d(x, y)

val p = point3d(1, 2, 3)
val a: point2d = p    // 编译错误，隐式切片
val b = point2d(p)    // 显式复制，b 只含 x 和 y
ref c: point2d = p    // 借用 p 的基类部分
```

通过只读 `ref` 或 `view` 借用基类部分时，原对象保持完整，虚调用仍按实际类型分派。

### 模板方法与虚分派

**已确认**　虚方法可以使用所属类型的模板参数。首版禁止虚方法声明自己的模板参数，包括 `virtual fun` 和 `abstract fun`。即使编译器能看到全部实现和调用点，这条规则也保持不变。

类和结构体中声明自身模板参数的方法采用静态分派。普通 `interface` 中的这类方法必须提供默认实现，允许通过接口引用调用，不能用 `override` 重写。`concept interface` 只用于编译期约束，可以要求实现方提供模板方法，无需给出默认实现。

```jvav
interface reader<T> {
    fun read(): T
    fun read_as<U>(): U = read() as U
}

fun read_number(r: reader<int>): double = r.read_as<double>()
```

调用点按 `T = int`、`U = double` 静态实例化 `read_as`。方法体内的 `read()` 仍根据 `r` 指向的实际对象虚分派。

**已确认**　同一类型允许多个同名主方法模板，按实参匹配。例如 `fun f<T>(x: T)` 与 `fun f<T>(x: T, n: int)` 可以并存，各自拥有专用化和约束重载。仅改变形参名不能区分两个主模板。在同一查找层级中，优先匹配普通方法。显式提供模板实参或没有可行的普通方法时，才匹配方法模板。实例方法只需指定方法自身的模板实参，所属类型的实参由接收者及其继承关系确定。静态方法没有接收者，沿用所属类型的模板形参在前、方法自身的模板形参在后的调用方式。例如 `A<T>` 中的 `static fun f<U>(x: U)` 可以用 `A.f<int, bool>(true)` 调用。

在 `concept interface` 中，同名要求逐项检查。`fun f<T>(arg: T): T` 可由 `fun f<U>(arg: U): U` 满足。仅提供 `fun f(arg: int): int` 不能满足该模板要求。若同一个接口还要求 `fun f<T>(arg: T, n: int): T`，实现方须同时满足两个签名。

### object 与运行时类型信息

**已确认**　`object` 是特殊的通用类型。基本类型、结构体、类、枚举、数组和函数值等都可以在满足相应持有或借用要求时转换为 `object` 或通过它借用。普通类型无需显式继承 `object`，也不因此增加对象头。结构体保留值语义，类引用保留对象身份。

**已确认**　持有型 `object` 采用 `std::any` 的可复制性要求。在构造、赋值或向容器插入元素时，只要需要把具体值存入持有型 `object`，就必须在编译期确认该值支持复制构造。即使本次使用移动或原地构造，也不能存入仅可移动的值。

复制 `object` 时，值类型遵循自身的复制构造规则，类引用仍指向同一对象。检查类引用的可复制性无需复制类实例。借用形式 `view object`、`ref object` 和 `mut ref object` 无须取得所有权，可以访问不可复制的值。借用仍须遵守原有的权限和生命周期限制。

```jvav
// 假设 file 是只能移动的结构体，inspect 的形参为 view object。
val handle = file("log.txt")
inspect(handle)                   // 允许，临时借用
val owned: object = move handle   // 编译错误，file 不支持复制构造
```

**试行方案**　需要持有任意具体类型的值时，通用 `object` 占两个机器字。第一个字指向实际类型共享的描述信息，第二个字保存内联值、已有对象引用或外部存储地址。描述信息可用于识别类型、分派操作、复制、移动和析构。使用这一表示无需先证明整个程序只会出现有限几种具体类型。暂不固定跨模块的二进制布局。

| 用途 | 基本成本 |
|---|---|
| 已知具体类型或模板实例 | 直接使用原有布局，静态可确定的操作直接调用 |
| 临时借用 `view object` | 需要动态类型时可传递数据地址和类型信息，借用本身无需复制或分配载荷 |
| 持有小型值 | 大小、对齐和移动语义允许时直接存入第二个字 |
| 持有类对象 | 保留同一个对象的引用，依照原有所有权规则管理生命周期 |
| 持有无法内联的值 | 使用独立存储，保留值语义。需要动态分配时受 `noalloc` 约束 |

以机器字和指针均为 8 字节的目标为例，假设以下结构体都可按字节搬移，且按自然对齐布局。

```jvav
struct point(val x: int32, val y: int32)
struct bounds(val low: point, val high: point)

val items = vector<object>()
items.push_back(42)
items.push_back(point(1, 2))
items.push_back(bounds(point(0, 0), point(4, 5)))
```

按此方案估算，三个已用元素槽共占 48 字节。整数和 8 字节的 `point` 内联，16 字节的 `bounds` 另需 16 字节的载荷存储。此估算未计容器自身、预留容量、分配器开销及各类型共享的描述信息。普通 `vector<point>` 的元素仍只占 8 字节。

**实现**　[向量存储](../../src/stdlib/collections/vector.jvav) 和 [元素生命周期操作](../../src/stdlib/memory/allocator.jvav) 需要根据元素的语义决定搬移和清理方式。异构元素须按各自的类型描述执行清理。描述指针不能当作对象句柄释放。若载荷依赖固定地址或存在必须执行的移动操作，仅凭大小不能判定能否按字节搬移。

**已确认**　`object` 不提供通用的 `==`，也不由此派生 `!=`。相等运算符按操作数的静态类型和可见声明解析。找不到适用的比较时，编译期报错。运行时不根据两个载荷的类型重新查找重载。内联或其他优化不改变此规则。

```jvav
// 假设没有额外声明的比较运算符。
val a: object = 42
val b: object = 42
val same = a == b  // 编译错误，即使两个值都来自 int

fun equal<T, U>(a: view T, b: view U): bool = a == b
```

模板实例中的 `T` 和 `U` 支持比较时，`equal` 使用相应的比较规则。对已经擦除类型的值，可以先收窄到支持比较的具体类型。

**暂缓**　暂不为 `object` 引入通用的 `to_string()`。保留具体类型已有的字符串转换方法和标准库[直接写入输出缓冲区](../../src/stdlib/io/print_buffer.jvav)的能力。`print` 和 `println` 无需先为每个值构造中间字符串。向调用方提供的输出目标写入的 `format_to` 仍是候选方案。

#### 指针与运行时类型信息

**已确认**　`object*` 指向 `object` 存储，可以携带或间接取得运行时类型信息（RTTI）。`void*` 只表示无类型地址，不能通过它查询动态类型。两者均保持单指针大小。持有型 `object` 采用上述试行布局时，`object*` 可通过所指存储中的类型描述识别载荷，无需给每个指针增加一个机器字。

`object*` 和 `void*` 之间允许双向显式转换，两个方向都要求 `unsafe`。转换保留所指存储的地址，不取出载荷，也不改变存储中的类型描述。

```jvav
var value: object = 42
val p: object* = &value
unsafe {
    val raw = p as void*
    val restored = raw as object*
    println((*restored) is int)  // true
}
```

转换不会凭空生成类型信息。将一个普通 `int` 的地址经 `void*` 转成 `object*`，不能据此把该整数当作 `object` 解引用。调用者须确保访问时存在有效且正确对齐的 `object` 存储。往返转换仍遵循[指针规则](chapters/zh-CN/storage.tex)，不得扩大可访问范围、提升权限或延长生命周期。

#### 跨模块类型身份

**已确认**　类型身份由所属包和模块中的声明及完整模板实参确定，包括值模板实参。不同模块引用同一声明的相同实例时，`is`、`as` 和 `as?` 须识别为同一类型。同名且布局相同的独立声明仍为不同类型。ABI 不兼容的模块不得将相关类型当作兼容类型互操作。

**实现方向**　链接或加载时尽量统一共享类型描述，以指针相等快速判断精确类型。描述未统一时须核对完整类型身份，不能仅因描述地址不同就判定类型不同。未参与运行时类型操作的类型无需生成完整的反射信息。

### 编译期反射

**已确认**　首版只支持编译期反射。保留运行时多态、`is`、`!is`、`as`、`as?` 和 `object` 类型擦除所需的类型信息。编译期反射本身不要求为每个类型生成运行时字段表、方法表或名称字符串。

**暂缓**　通过 `obj.get_type()` 查询运行时实际类型、将类型描述作为运行时 `Type` 值传递，以及运行时按名称访问字段、调用方法或构造对象。

**已确认**　`typeof(...)` 统一取得编译期类型描述。可以传入类型名、完整模板实例、类型模板形参或表达式。`typeof(Point).fields` 查询字段描述，`Point.fields` 仍按普通静态成员规则查找。类型名本身不会隐式变成反射值。

```jvav
constexpr val t = typeof(Point)
constexpr val fields = typeof(Point).fields
constexpr val points = typeof(Vector<Point>)
```

在模板中，`typeof(T)` 描述实例化时传入的类型，保留完整的模板实参。`typeof(expr)` 检查表达式是否合法，取得其静态类型，不执行表达式。下例中，即使优化器能推断出实际对象，静态类型查询结果仍为 `Animal`。

```jvav
val animal: Animal = Dog()
constexpr val declared = typeof(animal)  // Animal
val dog = animal is Dog                  // true
```

**已确认**　`typeof(T)` 提供下列编译期查询。可见范围遵循当前作用域的[成员访问控制](#成员访问控制)，包括通过 `friend` 获得的权限。

| 属性 | 查询结果 |
|---|---|
| `fields` / `all_fields` | 可见字段 / 全部字段，均包含继承的字段和静态字段 |
| `methods` / `all_methods` | 可见方法 / 全部方法 |
| `constructors` / `all_constructors` | 可见构造函数 / 全部构造函数 |
| `base` | 直接基类 |
| `interfaces` | 实现的接口 |
| `template_arguments` | 模板实参 |

字段按基类优先、同一类型内按声明顺序枚举。`field.declaring_type` 标明声明字段的类型。读取元数据无需 `unsafe`，取得或传递字段描述本身不授予读写权限。

**已确认**　`for constexpr` 在编译期逐项展开反射结果，可用 `if constexpr` 过滤。下例只为可见的实例字段生成输出语句。字段的选择在编译期完成，读取对象的字段值和输出仍可在运行时执行。

```jvav
fun print_fields<T>(obj: view T) {
    for constexpr (field in typeof(T).fields) {
        if constexpr (!field.is_static) {
            println(field.name, " = ", field.get(obj))
        }
    }
}
```

通过 `field.get(obj)` 和 `field.set(obj, value)` 读写字段时，在操作所在位置检查可见性。允许用显式 `unsafe` 绕过这项检查，作用范围沿用[现有的块和前缀表达式规则](chapters/zh-CN/storage.tex)。这一例外仅适用于反射访问。普通的具名成员访问仍遵循原有可见性规则。

假设 `field` 是从 `typeof(counter).all_fields` 取得的 `private var count: int` 的字段描述，调用方没有访问该字段的权限，`c` 是可写的 `counter` 实例。

```jvav
val n = field.get(c)                 // 编译错误，字段不可见
unsafe {
    val previous = field.get(c)     // 允许
    field.set(c, previous + 1)      // 允许
}
```

绕过可见性时仍须满足类型、可写性、借用和生命周期规则。已经初始化的 `val` 字段不可借此改写，普通 `var` 字段也不能通过只读路径写入。

**已确认**　`methods` 枚举当前类型的有效方法。保留继承的方法和各个不同重载，已被重写的声明不再单列。重写多个声明的同一实现只列一次。原声明可以通过 `base.methods` 查询。`all_methods` 只取消可见性过滤，沿用同样的重写和重载规则。构造函数仅枚举当前类型的声明。

| 描述 | 编译期属性 |
|---|---|
| 类型 | `name`、`size`、`alignment` 和前述类型查询 |
| 字段 | `name`、`type`、`declaring_type`、`is_static`、`is_mutable` |
| 方法 | `name`、`return_type`、`parameters`、`declaring_type`、`is_virtual`、`is_static` |
| 参数 | `name`、`type`、`has_default` |
| 具有访问控制的声明 | `visibility` |

**已确认**　`field.get(obj)`、`field.set(obj, value)`、`method.invoke(obj, args...)` 和 `constructor.invoke(args...)` 在编译期解析，分别生成普通的字段访问、方法调用或构造。虚调用保留动态分派语义。无需为此生成运行时反射表。

### 哈希能力

**已确认**　`object` 不提供通用的 `hash_code()`。标准库通过概念接口 `Hashable` 在编译期检查哈希能力。基本类型由标准库提供实现。用户类型可以自行定义 `hash_code()`，无需显式声明实现接口，也不要求虚分派。

```jvav
concept interface Hashable {
    fun hash_code(): usize
}

struct point(val x: int, val y: int) {
    operator ==(a: point, b: point): bool = default
    fun hash_code(): usize = default
}
```

结构体可用 `= default` 生成逐字段哈希。哈希容器使用默认键操作时要求键类型支持相等比较和哈希。按键的相等规则比较相等的值必须产生相同的哈希值。仅存储或传递普通值不会引入哈希要求。

## 成员访问控制

**已确认**　未声明 `friend` 的成员默认 `public`，逐成员声明。保留文件级 `private`，暂不引入 C++ 权限区块。成员 `private` 允许声明类型内部访问同类型其他实例。扩展函数不因位于同一文件获得成员私有访问权。构造函数也可以限制访问。

| 修饰符 | 声明类型内部以外的可见范围 |
|---|---|
| `private` | 无 |
| `private protected` | 同模块派生类型 |
| `protected` | 派生类型 |
| `internal` | 同模块 |
| `protected internal` | 同模块或派生类型 |
| `public` | 所有能访问声明类型的调用方 |

### 成员级友元

**已确认**　`friend` 是上下文关键字，只为紧随其后的成员追加授权。首版须显式写出该成员的访问修饰符。私有成员写作 `friend(renderer) private var handle: int`，省略 `private` 的简写暂缓。与 `protected`、`internal` 等组合时，原有可见范围保留。

授权目标可以是类型、函数或指定类型的方法。逗号分隔多个目标。函数或方法只写名称时授权整个重载集，附上形参类型列表时仅授权匹配的重载。

```jvav
class texture {
    friend(renderer) private var handle = 0
    friend(renderer, debugger) protected var state = 0
    friend(renderer.draw) private var draws = 0
    friend(render(texture)) internal var flags = 0
    friend(load_texture) private texture(path: string) {}
}
```

授权不继承、不传递、也不自动双向生效。若 `a` 的成员授权给 `b`，则 `b` 的派生类型和 `b` 自己的友元都不会因此获得权限，`a` 也不会因此获得访问 `b` 私有成员的权限。

### 模板、派生类型与模块边界

**已确认**

- 由同一模板定义生成的不同实例可互访私有成员。单独编写的全特化、偏特化各自判断权限，不因属于同一模板族而获得其他定义的私有访问权。
- 派生类型 `D` 凭 `protected` 权限访问继承的实例成员时，可通过自身或静态类型为 `D` 及其派生类型的接收者访问。仅有基类或兄弟类型的接收者不满足此条件。若另有 `friend` 授权或满足 `protected internal` 的同模块条件，仍可通过相应权限访问。
- `internal` 以 Mamba 和 KDJ 确定的独立编译模块为界。同模块可跨文件和命名空间访问。不同模块共享命名空间或静态链接到同一程序都不会合并权限。内联不改变原访问位置的权限。

## 构造与字段初始化

对应 `storage.construct`、`expr.args`、`expr.overload`。

**已确认**

- 类和结构体可以在类型名及模板形参后声明主构造函数。带 `val`、`var` 的形参同时声明字段，普通形参只参与初始化。没有其他成员时可省略类型体。沿用普通函数的具名实参、默认实参和重载规则。先按源码顺序求值显式实参，再按形参顺序求值缺省实参。
- 字段有初始化式时允许省略类型，初始化式可引用先前已初始化的字段。未声明构造函数时自动提供逐字段构造。
- 直接用类型名声明自定义构造函数，取消 `constructor` 语法。用 `: this(...)` 委托同类型构造，禁止循环委托。有主构造时在继承列表初始化基类，无主构造时可用 `: super(...)`。
- 支持多个 `init` 块。基类先构造，再初始化主构造形参字段，随后按源码顺序执行类型体的字段初始化式和 `init` 块，最后执行委托后的构造函数体。
- 未初始化字段的首次赋值直接在字段存储位置构造，允许不可复制且不可移动的成员。正常完成时每个 `val` 字段须恰好初始化一次。不引入 C++ 风格的成员初始化列表。

**实现说明**　构造函数提前执行 `return` 或 `return this` 时与到达末尾一样检查全部字段的初始化状态。不能通过返回另一个对象替换正在构造的对象。进入 `catch` 时按可能抛出对应异常的位置检查已初始化的字段。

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

### 构造与析构期间的虚调用和异常处理

**已确认**　`struct` 和 `class` 遵循相同规则。

- 构造或析构某一层时，对正在构造或析构的对象发起的虚调用，以当前层为分派上限。直接调用和经其他函数间接发起的调用遵循同一规则。构造基类时不调用派生层的重写，回到基类析构时也不再调用派生层的重写。
- Mamba 检查当前层的初始化状态。直接或间接访问尚未初始化的字段，或调用当前层尚无实现的抽象方法，均为编译错误。
- 构造函数可以抛出异常。构造失败时，按完成构造的逆序清理成员和基类。尚未完成构造的对象不执行自身的析构函数。
- 析构函数隐含且必须满足 `noexcept`。允许在内部捕获并处理异常。按[异常集合规则](chapters/zh-CN/exceptions.tex)推导出仍有异常可能逃逸时，编译报错。
- 通过基类持有的对象在最后一个拥有者释放时，从实际类型开始执行完整的析构链。无需声明 `virtual` 析构函数。实际类型已知时可以直接调用析构函数。

例如，基类和派生类都重写或定义了 `speak()`，且各自在 `init` 和析构函数中调用它。构造和销毁一个派生对象时，这四次调用依次选择基类、派生类、派生类、基类的实现。

## RAII、复制、移动与遮蔽

对应 `access.owner`、`access.move`、`access.dtor`、`storage.construct`。

**已确认**

- 两种类型都用 `~类型名()` 析构，泛型析构名不重复模板实参。结构体按 RAII 管理资源，类在最后一个拥有者释放时析构。正常退出、提前退出和异常展开均需清理。完整对象先执行派生析构体，再逆序清理已构造的成员，最后清理基类。
- 复制构造使用类型名和 `view` 来源，移动构造使用类型名和 `move` 来源。`= default` 显式请求默认实现，`= delete` 禁止相应操作。`move`、`delete`、`default` 为上下文关键字。
- 移动构造隐含且必须满足 `noexcept`。采用破坏性移动。成功移动后原绑定的生命周期结束，不再析构，也不能重新赋值。存在仍会使用的冲突借用时，禁止移动。

**实现说明**　Mamba 在编译期能确定字段的构造次序时，直接按逆序生成清理操作。若不同构造函数或执行路径改变了带析构、复制或移动行为的字段的完成顺序，当前实现会在最后一个字段之后存放这部分字段的序号，计入 `sizeof`，保留原字段偏移。此做法只描述当前实现，外部 ABI 仍见 O21。

### 复制与移动的自动生成

**已确认**　下表描述各项声明对结构体值的影响。自动生成和 `= default` 都要求基类和所有字段支持相应操作。复制类引用仍指向同一对象，无需复制类实例。

| 声明 | 复制构造 | 移动构造 |
|---|---|---|
| 未自定义复制、移动或析构 | 自动生成 | 自动生成 |
| 自定义析构 | 不自动生成 | 仍可自动生成 |
| 自定义复制构造 | 使用自定义实现 | 仍可自动生成 |
| 自定义移动构造 | 不自动生成 | 使用自定义实现 |
| 删除复制构造 | 禁止 | 不影响移动规则 |
| 删除移动构造 | 不影响复制规则 | 禁止 |

```jvav
struct file(val fd: int) {
    ~file() { close(fd) }
}

val a = file(3)
val b = a       // 编译错误，自定义析构关闭了自动复制
val c = move a  // c 接管资源，a 不再关闭文件
```

复制构造默认允许隐式调用。若声明为 `explicit buffer(view other: buffer)`，则须显式写出 `buffer(source)`，不能用 `val copy = source` 隐式复制。

**已确认**　默认复制赋值和移动赋值复用对应的构造函数。先准备新值，成功后再析构旧值并将新值放入目标位置。若准备新值失败，目标保留原值。保持可观察行为时，Mamba 可以省去中间存储。

### 原地构造与返回

**已确认**　依赖固定地址的类型可以删除移动构造。直接构造同类型的返回值时，保证在最终位置构造，即使关闭优化，也无需可用的复制或移动构造。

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

返回局部拥有值时优先在返回位置直接构造，其次自动移动，移动不可用时尝试合法的复制。借用参数不参与自动移动。

### 局部变量遮蔽

**已确认**　允许同一作用域的局部变量遮蔽。先在旧作用域中解析初始化式，再引入新绑定，允许改变类型和可变性。遮蔽只改变名称查找，旧绑定保持原有析构时机。物理存储仅在原存储不再被占用、布局合适且不破坏地址与借用保证时复用。

```jvav
fun update() {
    val guard = mutex.lock()
    val guard = 42
    modify_data()  // 原来的 guard 仍然持有锁
}

val data = read_bytes()
val data = decode(move data)
val data = parse(move data)
```

## 数值与类型转换

对应 `lex.float`、`types.general`、`expr.cast`、`temp.dynamic`、O03。

**已确认**

- `float` 使用 binary32，字面量后缀为 `f` 或 `F`，无后缀的浮点字面量为 binary64 的 `double`。两个浮点操作数取能容纳双方的类型。
- 整数与浮点混算时检查整数能否无损转换到已有浮点操作数的类型。无法证明无损则要求显式转换。例如 `int16 + float` 得到 `float`，任意 `int32 + float` 不自动提升为 `double`。编译期常量及契约已限制的值可按实际可表示性判断。
- 对全范围整数，binary32 可精确表示最多 25 位有符号或 24 位无符号整数，binary64 对应 54 位和 53 位。超出连续精确区间仍有个别可表示的整数，例如 16777218 可以精确表示为 `float`，16777217 不行。
- 统一用 `x as T` 进行显式转换，取消 C 风格 `(T)x`。类型名调用 `T(...)` 表示构造。原始指针重解释仍受 `unsafe` 限制。`as` 按上下文识别。
- 浮点用 `as` 转整数时向零截断，越界饱和，正负无穷分别取上、下界，NaN 转零。`as?` 按实际数值判断能否无损转换。转换失败产生空值，即使在编译期就能确定失败也可正常求值。
- 用 `is`、`!is` 做运行时类型判断，保留编译期 `T is I`。类向基类隐式转换。强制向下转换用 `as`，检查失败时抛出可捕获异常。安全转换用 `as?`，匹配时保留对象身份，失败返回空值。接口之间可按实际实现横向转换。模板实例身份参与判断。

```jvav
val a = 3.75 as int       // 3
val b = 3.75 as? int      // 无值
val c = 42.0 as? int      // 有值，42
val d = 300 as? uint8     // 无值，超出范围
val e = 16777217 as? float // 无值，无法精确表示
val f = 16777218 as? float // 有值，可精确表示
val port = input as? uint16 ?: return
val dog = animal as? dog_type ?: return
```

**浮点特殊值**　`as?` 将 NaN 或正负无穷转为整数时返回无值，负零转为整数时得到零。浮点类型之间转换时保留无穷和零的符号。NaN 转换后仍为 NaN，不保证保留载荷位。

**自定义转换**　统一声明转换运算符。普通构造函数不会自行成为隐式转换。转换运算符默认隐式，`explicit` 限制为显式。初始化、赋值、传参和返回值复用转换。允许隐式转换参与内置运算符匹配，精确匹配优先。单次隐式转换最多经过一次用户定义转换，歧义报错。类型检查不调用自定义转换函数。

```jvav
struct meter(val value: double) {
    operator(x: double): meter = meter(x)
    explicit operator(x: meter): double = x.value
}
```

**已确认**　自定义转换的 `as` 和 `as?` 复用同一个转换运算符。`as` 传播转换异常。`as?` 先求值一次源表达式，源表达式的异常照常传播。随后按 [`try?` 的异常处理规则](chapters/zh-CN/exceptions.tex)捕获转换本身抛出的所有可捕获异常并返回无值。这些已处理的异常不计入向外传播的异常集合。

```jvav
// 假设 text 到 int 有自定义转换，read_text() 返回 text。
val a = read_text() as? int        // 读取失败时传播异常，转换失败时无值
val b = try? (read_text() as int)  // 读取或转换抛出异常时均无值
```

**已确认**　原始指针重解释允许 `unsafe (p as int*)` 和 `unsafe (p as? int*)`，两种形式都要求 `unsafe`。`as?` 检查目标对齐要求以及已知的存储范围等可验证条件，检查失败返回无值。检查通过仍无法保证所指存储中存在有效的目标类型对象。调用方负责保证解引用有效。转换不提升访问权限，也不延长生命周期。

**迁移**　覆盖标准库、示例、测试和工具生成代码，尤其注意指针后缀与乘号、可选类型后缀与三元问号的歧义。

## Optional 与符号化推理

对应 `except.optional`、`platform.dynamic`、`expr.call`、`effect.facts`。

**已确认的方向**

- 将 `T?` 推广到通用载荷，保留 `T??` 的嵌套状态。区分外层无值和外层有值但内层无值。避免仅为了可选表示而强制分配，优先利用已有的无效表示或内联标签。
- 后缀 `expr!!` 在该表达式求值处立即断言并解包一层，允许把失败提前到后续副作用之前。已证明非空时无需额外检查。
- 空值合并改用 `?:`，只检查是否有值。左侧只求值一次，有值时跳过右侧。与三元条件选择共存。

**可选函数值**　`(int?) -> int?` 的参数和结果可以为空，函数本身必定存在。`((int) -> int)?` 表示函数本身可以为空。给定 `using F = (int) -> int`，后者也可以写成 `F?`。`f?.(x)` 在 `f` 为空时跳过实参求值。若已证明 `f` 非空，可以直接写 `f(x)`。原生回调仍须遵守外部调用约定。

**已确认**　允许将 `T` 隐式包装为有值的 `T?`，禁止从 `T?` 隐式解包为 `T`。初始化、赋值、传参、返回和运算符匹配都不能为满足目标类型而插入解包。直接接受 `T?` 的重载仍可参与匹配。

**已确认**　智能类型收窄由 Mamba 的符号化推理完成。若通过分支、短路、提前退出、契约或已成功的检查证明稳定表达式非空，则在证明有效的路径上将其读取类型从 `T?` 收窄为 `T`，无需额外的运行时检查。发生可能改变该值的写入、别名修改或调用后，须重新判断证明是否有效。

```jvav
fun consume(x: int) {}

fun example(x: int?) {
    val a = x          // int?
    val b: int = x     // 编译错误
    consume(x)         // 编译错误
    val c = x + 1      // 编译错误，内置整数加法不接受 int?
    consume(x ?: 0)    // 无值时使用 0
    consume(x!!)       // 无值时抛出异常
}

fun increment(x: int?) {
    if (x != null) {
        val n: int = x  // 该分支中 x 已收窄为 int
        consume(x + 1)
    }
}
```

**已确认**　普通 `.` 支持 Optional 接收者。访问载荷成员时检查接收者是否有值，无需写 `!.`。此规则仅适用于成员访问。假设 `user` 的类型为 `User?` 且尚未证明非空，`user.name` 合法，`val u: User = user` 仍是编译错误。

**已确认**　对无值的 Optional 执行普通成员访问或 `!!`，以及强制动态转换 `as` 的类型检查失败时，抛出可捕获异常。沿用[异常传播与推导规则](chapters/zh-CN/exceptions.tex)，可用 `catch` 或 `try?` 处理。可能逃逸的异常参与 `noexcept` 判定。`!!` 的失败可以捕获，原有 `try!` 仍将未处理的异常转为不可捕获的失败。

**安全访问**　`?.`、`?[i]`、`?.(args)` 支持连续短路。接收者为空时跳过后续访问、索引、调用实参及安全赋值右侧。已有非空成员可继续用普通点号，括号结束链。安全下标不解除范围检查。链式访问不额外叠加结果可选层级。

```jvav
val user = find_user(id)!!
prepare()
println(user.name)

val city = find_user(id)?.address?.city ?: "unknown"
```

**迁移**　空值字面量统一使用 `null`，由目标类型决定含义，必要时用 `as` 消歧。对于 `int*?`，`null` 表示外层无值，`null as int*` 可包装为有值的空指针。

**待定**　已证明必然抛出的操作如何诊断？空值合并赋值暂未确定。

## 表达式与控制流

对应 `stmt.selection`、`stmt.iteration`、`grammar.expression`、O02、O07。

**已确认**

- 支持 `condition ? a : b`，仅计算选中分支。保留语句形式，同时支持有结果的 `if / else`、穷尽的 `match`、`try / catch` 和多语句分支。表达式块取末尾表达式的值。
- 使用 `do { ... }` 表达独立块，保留现有花括号数组和闭包。引入底类型 `never`。`return`、`throw`、`break`、`continue` 可以出现在表达式中，求值时转移控制，不为所在分支产生普通结果。
- 复用 `for`、`while`、`do while`，不新增 `loop`。允许 `break expr` 将结果交给最近的循环。`break` 本身是 `never`，其载荷参与循环结果推导。

| 可达的正常出口 | 循环结果 |
|---|---|
| 所有正常出口都带值 | 各出口值的共同类型 `T` |
| 有带值出口，也可能自然结束或无值退出 | `T?` |
| 能正常结束，所有出口都不带值 | `void` |
| 没有正常出口 | `never` |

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

**正文**　分支和循环结果见 `expr.control` 与 `expr.loop`，两种问号表达式的结合方式见 `expr.general`。`break` 和 `return` 后换行时跳转不带值。可达性和类型判定独立于后端优化级别。

### 编译期循环

**已确认**　`for constexpr (name in source)` 是通用语法，可遍历编译期确定的整数范围、模板形参包和[反射结果](#编译期反射)。迭代序列必须能在编译期确定。即使关闭优化，Mamba 也按顺序逐项展开，每一项在独立作用域中实例化循环体，允许各项具有不同类型。空序列不实例化循环体。

遍历常量范围时，循环变量是编译期常量。遍历类型包时，循环变量指代当前类型。循环体中的普通语句仍可在运行时读取数据或产生副作用。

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

**正文**　[形参包规则](chapters/zh-CN/templates.tex) 规定 `for (x in args)` 对函数形参包逐项实例化。各项的类型和顺序在编译期已知，实参值仍可来自运行时。

**已确认**　`for constexpr` 和 `for (x in args)` 都遵循普通循环的跳转规则。`break` 退出最近的循环，`break expr` 沿用循环结果推导规则，`continue` 进入下一次迭代，`return` 返回外围函数。

只有在编译期确定会执行的跳转才截断实例化。无条件的 `break` 或由 `if constexpr` 选中且必达的 `break` 使后续迭代不再实例化。`continue` 在相同条件下只跳过当前迭代剩余部分的实例化。跳转是否执行若取决于运行时条件，后续代码仍须实例化并通过类型检查。

```jvav
fun print_prefix(n: int) {
    for constexpr (i in 0..<8) {
        if constexpr (i == 4) break
        if (i >= n) break
        println(i)
    }
}
```

上例只为 `0` 到 `3` 实例化 `println(i)`。调用 `print_prefix(2)` 时只输出 `0` 和 `1`。若把第一个 `break` 放进依赖 `n` 的分支内，即使内层 `if constexpr` 选中了它，也不能据此省略后续迭代的实例化。

## 运算符重载

对应 `expr.operator`、`grammar.operator`、`expr.overload`。

**已确认**

- 类型内部和顶层都可声明 `operator`，省略 `fun`，支持模板与约束。通常显式写出全部操作数。类型内声明 `[]`、`[]=` 和 `()` 时可省略接收者形参，顶层声明须显式写出接收者。乘法等交换顺序由作者另写反向重载，不引入交换律修饰符。
- 从 `==` 派生 `!=`，从 `<=>` 派生四个关系比较，从算术、位运算及移位派生对应的复合赋值。显式重载优先。不从复合赋值反推二元运算，不从加减推导自增自减。
- 顶层与类型内可见的重载进入同一候选集，沿用普通函数的重载决议。精确匹配优先于需要隐式转换的匹配。声明位置不提供额外优先级，无法选出唯一最佳候选时报告歧义。
- 支持多维下标、调用 `()`、解引用、一元运算、自增自减。取地址、短路逻辑、普通赋值、成员访问、空安全、三元运算保留内置语义。

```jvav
struct vector2(val x: double, val y: double) {
    operator *(v: vector2, s: double): vector2 =
        vector2(v.x * s, v.y * s)

    operator *(s: double, v: vector2): vector2 = v * s
}
```

### 相等与排序

**已确认**　允许显式声明 `operator ==(a: point, b: point): bool = default`，`default` 按上下文识别。先比较基类部分，再按声明顺序比较实例字段，遇到不相等的值立即返回 `false`。无法比较时，诊断指出具体基类或字段。模板类型在需要实例化该比较操作时检查。

**已确认**　用户类型不自动获得 `<=>`。字段声明顺序不决定类型的排序含义。作者显式实现 `<=>` 后，返回标准库枚举 `ordering`，由此派生四个关系运算符。

| `a <=> b` | 成立的派生关系 |
|---|---|
| `ordering.less` | `a < b`、`a <= b` |
| `ordering.equal` | `a <= b`、`a >= b` |
| `ordering.greater` | `a > b`、`a >= b` |
| `ordering.unordered` | 四个关系均为假 |

**暂缓**　用 `<=> = default` 请求编译器按字段顺序合成排序，以及由该默认实现一并生成 `==`。

### 下标读写

**已确认**　允许分别声明 `operator []` 和 `operator []=`，也允许只写一次 `operator []` 并返回元素引用。下表假设接收者和返回的引用具备相应权限。

| 声明 | 读取 `v[i]` | 写入 `v[i] = x` |
|---|---|---|
| 仅 `[]` 返回 `T` | 取得值 | 不允许 |
| 仅 `[]` 返回 `ref T` | 读取原元素 | 不允许 |
| 仅 `[]` 返回 `mut ref T` | 读取原元素 | 通过引用写入原元素 |
| 同时声明 `[]` 和 `[]=` | 调用 `[]` | 优先调用 `[]=`，即使 `[]` 返回 `mut ref T` |
| 仅 `[]=` | 不允许 | 调用 `[]=` |

位容器可以用 `[]` 读取一个布尔值，用 `[]=` 更新对应的位。对这种容器，`bits[next()] ^= true` 先读取、再计算、最后写回。复合赋值和自增、自减都只求值一次接收者和每个下标，读写使用同一个位置。

取址或建立元素借用需要实际存储。返回 `mut ref T` 时，`points[i].x = 42` 可以直接修改原元素的字段。只读访问不能借此获得写权限。按值读取 `int` 时，Mamba 可以直接取值，无须生成中间引用。

**已确认**　若 `[]` 返回独立的结构体值，即使有 `[]=`，首版也拒绝 `points[i].x = 42`。需要写回时显式读取、修改和赋值。直接对下标位置执行 `points[i] = value` 或复合赋值仍遵循上面的规则。

## 带数据的枚举

对应 `dcl.enum`、`stmt.selection`。

**已确认**　枚举成员可以作为独立类型。匹配具体成员时，分支模式可直接写成员名，也可用 `val` 显式解构。成员匹配成功后，`this` 指称本次匹配的值，静态类型收窄到该成员类型。守卫和 `->` 右侧的分支体共享这个接收者及显式解构引入的绑定。

**已确认**　将 `match` 理解为按顺序判断的 `if / else if`。主体表达式只求值一次，匹配本身不引入额外的复制、移动或借用模式。分支对载荷的访问沿用对应 `if` 分支中类型收窄后的权限和生命周期规则。例如，`message.write -> println(it)` 与 `if (msg is message.write) println(msg.it)` 对载荷的传参规则相同。

**正文**　[匹配规则](chapters/zh-CN/profile.tex) 沿用普通条件分支的收窄规则。守卫改变主体时，不再使用与改写结果矛盾的收窄事实。

**已确认**　枚举成员可以声明自己的实例方法。分支中沿用实例方法的名字查找规则，允许省略 `this.`。局部名字优先，同名时用 `this.x` 明确访问成员字段。

**已确认**　只有一个载荷时可以省略字段名，`write(string)` 等价于 `write(it: string)`。分支和成员方法都能用 `it` 或 `this.it` 访问该字段。嵌套闭包的隐式形参 `it` 遮蔽同名字段时，仍可用 `this.it` 访问载荷。两个或更多载荷必须全部具名。

在 `message.write` 分支中，`this` 的类型为 `message.write`，`it` 的类型为 `string`。在 `message.move` 分支中，`is_origin()` 等价于 `this.is_origin()`。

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

**已确认**　嵌套匹配遵循普通作用域规则。内层的 `this` 遮蔽外层接收者，需要同时使用两者时可在进入内层前声明 `ref outer = this`。无需专用的接收者标签语法。

**已确认**　枚举和 `bool` 的匹配无论用作语句还是表达式都须穷尽，可以用 `else` 覆盖剩余情况。带守卫的分支不计入穷尽性覆盖。守卫为假时继续尝试后续分支。重复的无守卫分支和已被前面分支完全覆盖的分支均报错。对整数、字符串等开放取值范围使用 `match` 表达式时须有兜底分支。结果类型沿用普通分支的共同类型推导规则。

**迁移示例**　早期原型中的 `data(int, string)` 需改为具名声明，例如 `data(size: int, content: string)`。相应的 `val event.data(n, _) -> n` 可以保留，也可改写为 `event.data -> this.size`。

### 成员类型与局部绑定

**已确认**　省略类型标注时，`val` 和 `var` 采用相同的推导规则。以具体成员构造式初始化时，绑定保留该成员的静态类型。后续赋值不能改变推导出的类型。需要在同一变量中切换成员时，显式声明所属枚举类型。

```jvav
val initial = message.move(10, 20)  // message.move
var point = message.move(10, 20)    // message.move
point = message.move(30, 40)        // 允许
point = message.quit                // 编译错误

var current: message = message.move(10, 20)
current = message.quit              // 允许
```

**已确认**　成员值可隐式转换到所属枚举。反向使用 `is`、`as`、`as?` 及智能类型收窄。同一枚举的不同成员作为条件表达式的分支时，以所属枚举为共同类型。

### 载荷生命周期与布局

**已确认**　枚举采用值语义，只对当前活跃成员的载荷执行构造、复制、移动和析构。默认使用标签和可容纳最大载荷的联合存储，满足各成员的对齐要求。Mamba 可利用载荷的无效位模式编码成员身份，省去独立标签。枚举本身不隐式分配堆存储，默认布局不承诺与 C ABI 兼容。

### 泛型枚举的成员推导

**已确认**　独立成员类型只需要它实际依赖的模板参数。构造成员时，无须为其他成员独有的参数提供实参。需要完整枚举类型时，可从目标类型或共同参与推导的分支补全实参。

```jvav
enum result<T, E> { ok(T), err(E) }

val success = result.ok(42)              // result.ok<int>
val failure = result.err("oops")         // result.err<string>
val a: result<int, string> = success
val b: result<int, string> = failure
val outcome = condition ? success : failure  // result<int, string>
```

若 `ok` 自身的成员函数也依赖 `E`，则 `E` 同样参与该成员类型的推导。

### 间接存储

**已确认**　由标准库实现 `indirect<T>`。它拥有单独存储的 `T`，按 `T` 的复制语义构造副本，移动时可转移存储所有权，析构时销毁对象并释放存储。Mamba 不按类型名特判 `indirect`。

```jvav
struct node {
    val value: int
    var next: indirect<node>?
}
```

**实现**　[标准库间接存储](../../src/stdlib/memory/indirect.jvav) 复用[分配器](../../src/stdlib/memory/allocator.jvav) 和通用的原地构造、显式析构操作。确定 `indirect<node>` 布局时无需知道 `node` 的完整布局，实际分配时才需要。

### 成员访问与自动解引用

**已确认**　`p.member` 从 `p` 本身开始查找。`(*p).member` 先显式解引用一次，从该结果开始查找。两种写法都允许继续自动解引用，显式的 `*` 决定跳过几层包装。

每层先按现有规则查找自身成员、内建操作和扩展。仅在这一层找不到名字时，才通过返回 `ref T` 或 `mut ref T` 的一元 `operator *` 进入下一层。按值返回的重载只用于显式解引用。找到名字后即停止，实参不匹配或访问权限不足时报告错误。查找有歧义或解引用形成循环时也报告错误。自动解引用遵守与显式解引用相同的权限和生存期约束。

假设 `p` 的类型为 `indirect<indirect<point>>`，两层包装和 `point` 都有 `size()`，仅 `point` 有字段 `x`。

| 表达式 | 查找结果 |
|---|---|
| `p.size()` | 外层包装的 `size()` |
| `(*p).size()` | 内层包装的 `size()` |
| `(**p).size()` | `point` 的 `size()` |
| `p.x`、`(*p).x`、`(**p).x` | 同一个 `point.x`，分别自动解引用两次、一次、零次 |

自动解引用只用于这里的成员查找。`p = other` 给包装对象赋值，`*p = other` 给显式解引用一层后的位置赋值。

### 递归类型的布局

**已确认**　`struct` 字段和 `enum` 载荷遵循相同的有限布局规则。直接或经过其他类型形成的按值包含环均为编译错误。给按值存储的递归字段加上 `?` 仍需容纳有值时的完整对象。Mamba 不自动插入 `indirect<T>`。程序可以显式使用 `indirect<T>` 等间接存储来打断环。类字段存储对象引用，因此 `class` 可以直接声明指向自身的字段。

```jvav
struct bad_node { var next: bad_node? }              // 编译错误
struct node { var next: indirect<node>? }           // 允许
class linked_node { var next: linked_node? }        // 允许

enum list {
    end,
    cons(head: int, tail: indirect<list>)
}
```

**迁移**　[枚举条款](chapters/zh-CN/profile.tex) 和[记录布局](chapters/zh-CN/storage.tex) 都要求按值存储的载荷具有有限大小。[链表用例](../../src/mamba/tests/features/sum.py) 使用具名载荷和显式间接存储，并单独验证直接递归诊断。

## 仍需讨论的问题

1. 继承和多态记录的外部布局、字段偏移与 C ABI。`object` 的双字布局仅供试行。
2. 多个被重写声明给出不同默认实参时，通过派生类型省略该实参的规则。
3. 已证明必然失败的可选值检查的诊断方式，以及是否引入空值合并赋值。

## 实现和验证入口

- [中英文草案](CONTRIBUTING.md)共用条款标识符和标准库概要。[语法](chapters/zh-CN/grammar.tex)列出各类声明与表达式的产生式。
- [Mamba 特性用例](../../src/mamba/tests/features/)以编译、链接、执行和拒绝非法程序分别验证可观察行为。
- [编辑器协议用例](../../src/lsp/tests/features.py)检查诊断、补全、悬停、签名、定义、引用、重命名和文档符号。
