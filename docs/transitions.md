# State transitions

Both Mamba command-line drivers have an experimental implementation of
the [state transition design](draft/chapters/zh-CN/design.tex). A producer
computes replacements for fields of one named root. The caller chooses
when to write them back.

```jvav
struct point(var position: int, var velocity: int, var acceleration: int, var color: int)

pure fun advance(p: transition point, dt: int): transition point {
    val next = p.velocity + p.acceleration * dt
    return {
        position = p.position + next * dt
        velocity = next
    }
}

fun step(p: mut point, dt: int) {
    val movement = advance(p, dt)
    p.color = 7
    transition(p) = movement
}
```

Here the producer reads position, velocity and acceleration. It replaces
position and velocity. Changing color between computation and application
is allowed. A second application of `movement` is an error. For immediate
application, write `transition(p) = advance(p, dt)`.

## Describing a change

Put the root first and give the parameter and result the same
`transition T` spelling. Use an ordinary struct or class with independently
writable fields. The root supplies read access to field paths such as
`p.position.x`. Write `position.x = expression` inside the result block.
Every read observes the input, so `return { a = p.b; b = p.a }` exchanges
two fields. A local variable such as `next` lets multiple clauses share a
computed value. Clauses can be separated by line breaks, commas or semicolons.

Different return paths can supply different fields. An omitted field keeps
its value. A present replacement can itself be null. An empty `return {}`
requests no stores. Repeating a path or specifying both a path and its
descendant in one block is an error. Use an ordinary `if` to choose a
result block. A producer can also forward its result with a single
`return advance(p, dt)`. The forwarding function inherits the callee's
read and write paths. Cycles in forwarding are rejected.

The caller needs write access at application. All producers in an expression
finish before any stores begin. If computation throws, application performs
no stores. This rule does not undo independent side effects, roll back
failed setters or make several stores atomic.

## Saving, inspecting and deferring

An inferred `val movement = advance(p, dt)` and an annotated
`val movement: transition point = advance(p, dt)` compute the change
immediately. To inspect the projected state, bind
`val projected = movement.preview()` and read `projected.position`.
`movement.preview().position` also works for a computed result.
Inspection leaves the result available for application. Read the exact
updated path when a nested object is involved. Unchanged fields come
from the live root. A preview is local and read-only.

Use `val movement = defer advance(p, dt)` or
`val movement: defer transition point = advance(p, dt)` to postpone a
single call. The first request in the declaring block evaluates the
arguments and reads the root at that point. Bind a preview to request
the result before application. Later uses share that computation.
Moving or rebinding the root breaks its identity. A deferred binding
does not extend the lifetime of its inputs.

## Composition

| Form | Input to the second producer | Write conflicts |
| --- | --- | --- |
| `a.merge(b)` | Same root and compatible input state | Reject overlapping paths |
| `a.then { state -> slow(state) }` | Projected output of `a` | A later replacement of the same path wins |
| `advance(p, dt).parallel_merge(recolor(p, color))` | Same input, computed concurrently | Reject overlapping paths |

Composition consumes saved operands. The combined result can be saved,
inspected or applied. For `then`, use a single producer call with the
lambda parameter as its root. Neither intermediate state is installed.
Accessing a parent of a modified path or a child of a replaced path in
the second producer is unsupported.

Ordinary `merge` evaluates calls in order. The explicit parallel form
requires two direct calls to `pure` producers. Use simple local values or
literals as extra arguments. It uses [native threads](../src/stdlib/concurrency/thread.jvav)
on desktop targets. The caller runs the second computation and joins the
worker running the first. If both fail, the caller observes the worker's
failure and propagates the local exception. Capturing a class handle shares
the object. Keep shared inputs stable until both calls finish and synchronize
access to the target separately.

## Compiler boundaries

The [C++ driver pass](../src/mamba/src/code_analysis/transitions.cpp) and
[self-hosted pass](../src/mamba-jvav/src/code_analysis/parser/transitions.jvav)
collect declarations across explicit inputs before expanding uses. Supply
producer and caller source files together. Use distinct producer names
and direct unqualified calls. Generic root types use the usual template
syntax. The word `transition` remains contextual.

The passes lower reads to non-owning inputs and results to records containing
only possible replacements. A field that may be absent carries a presence
indicator. A single unconditional field uses the field value directly.
Immediate application of that form lowers to a single assignment. For
multiple fields the inliner and optimizer may eliminate the intermediate
record. Generated names beginning
with `__jvav_transition_` are reserved in participating files.

Validity checks use lexical scopes and field paths. They reject visible
conflicting writes, including writes restoring an old value, and some
potentially mutating calls and aliases. They conservatively combine branches.
They cannot prove the absence of changes through arbitrary aliases, callbacks,
properties, pointers or other threads. Use plain fields and keep the root
and dependencies stable through application. Do not capture a saved result
in a closure or store it in a container. There is no runtime version check.

The lowered records are internal. General first-class transition parameters,
dynamic indexing, overloaded producer lookup and separately compiled producer
metadata are outside this implementation. The standalone analysis API and
language server do not run this pass. Diagnostics issued after expansion
can refer to generated text and positions.
