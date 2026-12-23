# Function analysis and version comparison

A normal source check can discharge integer contracts and explain a failed proof with concrete arguments. Use `--analyze` to inspect a function and `--compare` to check a proposed replacement before committing to a refactor. Both operations run entirely in the compiler front end.

For an overloaded name, `--analyze` prints a separate report for each signature. For example, `--analyze fee` can report both `fee(int)` and `fee(int64)`. Version comparison pairs ordinary overloads by parameter types even when the definitions change order. A missing counterpart prevents a proof of equivalence for the set. In the editor, hover and navigation use the overload selected at the call.

The [three-person checkout example](../examples/checkout/main.jvav) shows how a coupon can increase the final price by invalidating free shipping. The [Chinese walkthrough](../examples/checkout/README.md) follows the counterexample, proves the pricing rule and checks that the three payments add up to the exact amount due.

## Find a failing input

Consider `fun divide(a: int, b: int): int = a / b`. Hover can suggest `requires b != 0` for either a public or a private function. A suggestion does not restrict calls or the input domain used for analysis and comparison. A divisor known to be zero remains an error.

Writing `requires b != 0` makes callers prove the condition. Writing `requires true` instead makes the definition account for every input allowed by the parameter types. For `fun divide(a: int, b: int): int requires true = a / b` the checker can replay `divide(0, 0)` and point to the zero divisor. Only a reproduced failure justifies reporting a counterexample. An inconclusive proof still leaves the explicit obligation unsatisfied.

Save this definition in `average.jvav`.

```jvav
fun average(a: int, b: int): int
    requires a >= 0 && b >= 0
    ensures result >= 0
{
    return (a + b) / 2
}
```

Run `bin/mamba --locale en average.jvav`. For `a = 1073741824` and `b = 1073741824`, the sum wraps to `-2147483648`. The return value is `-1073741824`. The diagnostic points to the function, the overflowing expression and the violated clause. A fix for these nonnegative inputs is `a / 2 + b / 2 + (a % 2 + b % 2) / 2`.

## Call a function in a contract

```jvav
import std.math

fun average(a: int, b: int): int
    requires a >= 0 && b >= 0
    ensures result >= min(a, b) && result <= max(a, b)
    = ((a as int64 + b) / 2) as int
```

Both `requires` and `ensures` can call a visible, symbolically evaluable `constexpr` function. The compiler resolves each name normally and checks the definition, including its input domain. Supply all arguments explicitly. The supported calls take integers by value and return integers of at most 64 bits. A call can use another call as an argument. Parameters denote entry values even after reassignment. The calls in the contract generate no runtime code.

For this example, the compiler proves that the widened addition fits, splits the comparisons according to the bodies of `min` and `max`, and proves both bounds by eliminating variables from linear inequalities. If the sum is `s` and the quotient is `q`, then `0 <= s - 2*q <= 1`. On the branch where `a <= b`, a quotient below `a` would require a remainder of at least 2. A quotient above `b` would require a negative remainder. The other branch exchanges the roles of the inputs.

For the original 32-bit addition the first positive equal inputs that cross the signed limit satisfy `2*t > 2147483647`. Mamba tries `t = 1073741824` and replays the function before reporting a violation. Crossing a representation limit by itself does not invalidate a contract.

### Polynomial identities and bounds

For straight-line integer code, Mamba tracks parameters, literals, local bindings and assignments through signs, addition, subtraction and multiplication. It shares repeated expressions and extracts common factors before expanding a product. For example, it can recognize `p * x + p * y` and `p * (x + y)` even when expanding `p` would exceed the analysis budget.

Version comparison and equality with a direct `constexpr` call on the same parameters can compare polynomial coefficients modulo the result width. For example, `(x + 1) * (x + 1)` and `x * x + 2 * x + 1` agree even at wraparound. The input domains must still be checked. Distinct polynomials may agree on the allowed domain, so differing coefficients alone never establish a difference.

```jvav
constexpr fun twice_product(x: int, y: int): int64 = 2 * (x as int64) * y

fun distance_squared(x: int, y: int): int64
    requires x >= -1000000 && x <= 1000000 && y >= -1000000 && y <= 1000000
    ensures result >= twice_product(x, y)
{
    val dx: int64 = x
    val dy: int64 = y
    return dx * dx + dy * dy
}
```

The bounds ensure that the intermediate values fit. Subtracting the right side of the postcondition from the left gives the square of `x - y`. Mamba can certify nonnegative quadratic forms by exact elimination, including forms with linear and constant terms. This check currently handles up to twelve parameters.

Hover and `--analyze` can show `ensures result == x * x + y * y` with the local names replaced by entry values. Remove both contracts and the display changes to `ensures result ≡ x * x + y * y (mod 2^64)`. With both inputs equal to −2147483648 the sum wraps to −9223372036854775808. The congruence remains valid and gives no sign guarantee.

When expansion is too costly or produces a long formula, the display can keep factors and combine repeated factors into powers, for example `(a + b + c + d)¹⁶`. Long formulas can be omitted. These display formulas do not extend the source grammar.

## When algebra is inconclusive

Mamba first applies ordinary range and data-flow checks, then tries applicable algebraic proofs. Bounded symbolic execution handles outstanding obligations such as a postcondition, a callee's precondition, a range conversion or a nonzero divisor. It follows the bound control-flow graph and evaluates direct calls from their definitions. Each integer operation uses its actual width, signedness and conversions. Contract comparisons use mathematical integers. The analysis honors short-circuit evaluation and keeps entry values separate from mutable locals.

The symbolic executor represents each bit by a reduced ordered binary decision diagram. At a failing location it intersects the allowed inputs with the conditions for reaching that location and violating the obligation. A nonempty intersection provides a counterexample. The search visits the first failing path in control-flow order. On that path it considers the low bit of each parameter in declaration order, then the next bit of each parameter, up to the most significant bits. It chooses zero whenever a satisfying assignment remains possible. Unconstrained bits are zero. This deterministic selection does not guarantee the smallest numbers. The checker substitutes the selected arguments back into the function and reproduces the violation before publishing a diagnostic. Related locations include the first few branch outcomes and direct call results along that path.

When a diagram exceeds its budget, a small set of concrete boundary cases can still refute the claim. Each candidate must satisfy the entry requirements and reproduce the failure. Exhausting those cases proves nothing. An unproved explicit obligation remains an error even if no witness was found.

## Inspect a function

Save the following in `billing.jvav`.

```jvav
namespace billing

fun remaining(total: int, used: int): int
    requires total >= 0 && used >= 0 && used <= total = total - used

fun shipping_fee(total: int): int {
    if (total >= 9900) return 0
    return 800
}
```

```sh
bin/mamba --analyze billing.remaining billing.jvav
bin/mamba --analyze billing.shipping_fee billing.jvav
```

The balance is between zero and `total`, and `result + used == total`. The fee is either 0 or 800. The equivalence `(result == 0) == (total >= 9900)` allows callers to reason backwards from a zero fee to the original total. A one-way implication does not permit this step.

Hover combines the two fee facts into `ensures result == (total >= 9900 ? 0 : 800)`. The first value applies when the condition holds, the second when it fails. This display requires exactly two possible integer results and a condition that selects one of them exactly over the admitted inputs. The full report keeps the alternatives and equivalence separate.

The compiler can also prove comparisons between an integer result and a parameter's value on entry. In the [checkout example](../examples/checkout/main.jvav), `savings` has no written postcondition. Its callers can rely on both `result <= face` and `result <= total`. If a change invalidates an inferred bound, the compiler withdraws it. Write `ensures result <= face` when breaking that guarantee should be an error in `savings` itself.

Analysis reports may contain mathematical equalities, alternatives and loop formulas beyond the grammar of explicit contracts. These formulas introduce no new keywords. The compiler can also report the following properties when it can prove them.

- A second application of a normalization yields the first result. The second call must itself be legal.
- Ordered inputs yield ordered results for a monotone function. Wraparound can invalidate this property even for `x + 1`.
- Exchanging two arguments preserves both the input domain and the result. Associativity is checked for closed binary operations on the full domain.
- A counted loop starting at zero and advancing by one preserves its index bounds. For a nonnegative `int` limit `n`, summing the indices in an `int64` accumulator gives the mathematical value `n * (n - 1) / 2`. The proof checks the maximum intermediate value.
- A recognized fill or copy visits every element in the half-open range `[0, count)`. The report distinguishes actual reads and writes from the memory permissions required at entry.
- A decreasing remainder magnitude proves termination for recognized Euclidean loops and recursive calls. A result guarantee alone says nothing about whether a function returns.

A report may also include an input that makes an operation wrap. Wraparound by itself is allowed. A failure to prove an optional property imposes no new requirement on the caller.

The resource checker tracks aliases of an exclusive handle. It warns about paths leaving an acquisition unbalanced, and distinguishes an explicit transfer of ownership. The hosted TCP checks distinguish a close attempt from a successful close, and track a shut-down write side separately. Test `is_open()` before retrying a failed close. Warnings do not change successful compilation into failure.

## Discover algorithms and algebraic laws

Hover over the functions in the [discovery examples](../examples/discovery/README.md), or select one from the command line.

```sh
bin/mamba --analyze wtf examples/discovery/floor_sum.jvav
bin/mamba --analyze tickets examples/discovery/bit_reductions.jvav
bin/mamba --analyze handoff examples/discovery/recurrences.jvav
bin/mamba --analyze disable examples/discovery/state.jvav
```

Mamba proposes laws and checks them against the bound operations, input domain and machine widths. A function's name provides no evidence for a law.

For a template, `--analyze` reports each concrete specialization used by the supplied sources. For example, add `fun sample(a: int, b: int) = gcd(a, b)` to a file that imports `std.math`, then select `--analyze std.math.gcd`. A proof for `gcd<int, int>` applies to that specialization only. Without a call to bind the types, an open template can remain unanalyzed.

| Example | What establishes the result |
| --- | --- |
| `wtf` | Pairing the floors at indices `i` and `a - i` over a complete period introduces `gcd(a, b)`. The proof checks the zero cases, the intermediate widths and the final cast. The cyclic group description requires `a > 0`. |
| `last_batch` | Every loop path preserves the common divisors and decreases the sum of the two nonnegative state variables. Every exit returns the surviving value. |
| `tickets` and `streak` | The change in the accumulator accounts for the bits removed in one iteration. Both count set bits. One visits only set bits, the other visits every significant bit. |
| `handoff` and `relay` | Two different pairs of assignments induce the same scalar recurrence with the same seeds. The recurrence holds modulo the result width, including after the first overflow. |
| `merged` | The binary operation is closed, associative, commutative and idempotent. The report also gives an identity, an absorbing element and a relationship with `common` under complementation. |
| `disable` and `mark` | Reapplying either update leaves the modeled fields unchanged. The call in `mark` can produce additional output, so the report leaves safe retry unproved. |

In the [composition example](../examples/discovery/composition.jvav), `take(take(total, a), b)` can become `take(total, a + b)` in `small`. The two arguments are each at most 2500, so their sum fits the coupon limit of 5000. The same change in `large` could violate that limit. The editor offers only candidates that rebind successfully and pass an equivalence check on the caller's entire domain. Select a code action to apply a change. Analysis alone leaves the source untouched.

## Read a complexity report

Each bound describes source-level growth with fixed-width operations counted at unit cost. It does not predict runtime, object layout or allocator overhead. `Θ` indicates a tight order in this model, `O` an upper bound, `0` no storage of that kind and `unknown` an unresolved bound. The whole section is omitted when all six fields are unknown.

| Field | What is counted |
| --- | --- |
| Time | Worst-case work, including recognized calls and loop bodies |
| Auxiliary space | Temporary storage and active frames, excluding borrowed input and the returned value |
| Output space | Storage for the returned value |
| Stack depth | Maximum number of simultaneously active frames |
| Peak heap | Maximum live heap storage, including returned allocations |
| Total allocation | Cumulative volume allocated, including storage later released |

Reserving space for `n` fixed-size elements, appending exactly `n` and returning the vector takes `Θ(n)` time and `Θ(1)` auxiliary space. The output occupies `Θ(n)`. Allocating and releasing an `n`-element buffer in each of `n` iterations gives a peak heap bound of `O(n)` and a total allocation bound of `O(n²)`. The analyzer checks that counter updates cannot wrap before assigning a finite trip count.

## Compare two implementations

Use the same function name in two source files. For example, put `fun is_even(x: int): bool = x % 2 == 0` in `before.jvav` and `fun is_even(x: int): bool = (x & 1) == 0` in `after.jvav`.

```sh
bin/mamba --compare is_even before.jvav after.jvav
```

Use the name visible in the main source file, including a file-private name, or qualify it with its namespace. The selected function must appear in both version files under the same namespace. Additional positional files are shared dependencies of both versions. Each version resolves its own standard library. The comparison is read-only and cannot be combined with a code emission option.

| Exit code | Meaning |
| --- | --- |
| 0 | Equivalent on all admitted inputs, or an analysis report was produced |
| 1 | Invalid invocation, unreadable source or compilation error |
| 2 | Different accepted inputs or return values, with a counterexample |
| 3 | Unknown, or no supported analysis for the selected function |

Comparison first checks compatible signatures and the effect model. It compares the input domains, including scalar ranges and preconditions. Only when the domains agree does it compare results over that whole domain. A narrower domain produces a witness accepted by only one version. Before reporting a difference the checker evaluates that concrete input again against both versions. An empty domain cannot yield a vacuous success.

For example, two versions of a product of scores in `int[0..100]` can differ at just `(3, 7)`. The parameter ranges fix all the high bits, so the exact model can isolate that input even though it lies away from all the boundaries. The same unrestricted product of two `int` parameters can exceed the analysis budget.

The exact model covers by-value Booleans and integers of up to 64 bits, local mutation, branches, direct calls and bounded execution. Selected summation loops also admit an inductive comparison. A proof of equivalence requires both implementations to return normally without observable effects. Aliasing, external calls, allocation, throwing, unconstrained recursion, unsupported instructions and exhausted budgets can all produce an unknown result. The comparison concerns the selected function and its dependencies. It does not certify a whole program, an ABI, timing or code generation.

## Editor protocol

The server advertises `experimental.analyzeFunction` and `experimental.compareFunction`. Both requests take a `textDocument` identifier and a UTF-16 `position` in the function definition. An optional `textDocument.version` rejects stale requests. A position outside a function returns `null`.

- `jvav/analyzeFunction` returns the signature, additional `ensures` formulas, proved properties, observations and any limitation. Optional `mathematics` contains the mathematical report. Optional `complexity` contains the strings `time`, `auxiliarySpace`, `outputSpace`, `stackDepth`, `peakHeap` and `totalAllocation`. Clients that display `properties` and `observations` already receive the formatted sections.
- `jvav/compareFunction` takes the entire previous document as `previousText`. It rebinds a separate snapshot using the active workspace dependencies. It returns `status` (`equivalent`, `different` or `unknown`), an explanation and, for a difference, a counterexample. Argument and result values are strings so that JavaScript clients preserve 64-bit integers.
- Ordinary diagnostics carry the same witness locations and messages as the driver in `relatedInformation`. Hover uses a smaller analysis budget than the full report and can omit results that require more work.
- `textDocument/codeAction` offers verified changes as `refactor.rewrite` or, when filtered to quick fixes, as `quickfix`.

Run the focused regressions with `python3 src/mamba/tests/proof.py build/project` and `python3 src/lsp/tests/proof.py build/lsp`.
