def verify(run, reject):
    run("""
var events = 0
class Leaf {
    val id: int
    ~Leaf() { events = events * 10 + this.id }
}
class Pair {
    val first: Leaf
    val second: Leaf
    ~Pair() { events = events * 10 + this.first.id + this.second.id }
}
fun exercise(): int {
    val pair = Pair(Leaf(1), Leaf(2))
    val alias = pair
    if (pair != alias) return 1
    return events
}
fun main(): int {
    if (exercise() != 0) return 1
    if (events != 321) return 2
    return 0
}
""")
    run("""
var events = 0
enum Failure { stopped }
class Child {
    ~Child() { events += 1 }
}
class Parent {
    val child: Child
    val value: int
    ~Parent() { events += 100 }
}
fun fail(): int { throw Failure.stopped }
fun main(): int {
    try {
        val live = Child()
        val incomplete = Parent(Child(), fail())
        return 1
    } catch (Failure.stopped) {
        if (events != 2) return 2
    }
    return 0
}
""")
    run("""
var count = 0
class Counted<T> {
    val item: T
    ~Counted() { count += 1 }
}
fun replace() {
    var owner = Counted<int>(1)
    val alias = owner
    var saved = owner
    owner = Counted<int>(2)
    if (count != 0 || alias.item != 1 || saved.item != 1) count = 100
}
fun main(): int {
    replace()
    Counted<bool>(true)
    return count
}
""", status=3)
    reject("class Bad { ~Bad(n: int) {} }", "destructor")
    reject("class Bad { static ~Bad() {} }", "destructor")
    reject("class Bad { ~Bad(): int = 1 }", "destructor")
    reject("enum E { bad } class Bad { ~Bad() { throw E.bad } }", "noexcept")
    reject("class Resource { ~Resource() {} } fun main() { Resource().deinit() }")
    reject("""
var released = false
class Resource { ~Resource() { released = true } }
pure fun use() { Resource() }
""", "pure function")
