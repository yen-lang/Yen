# YEN Compiler Status

YEN has two ways to run code:

| | `yen` (interpreter) | `yenc` (native compiler) |
|---|---|---|
| Best for | scripting, prototyping, the full stdlib | performance, shipping binaries, C interop |
| Typing | dynamic | static, inferred (`int`, `i8`…`u64`, `f32`/`f64`, `bool`, `string`, structs, `[T]`) |
| Speed | tree-walking interpreter | native code via LLVM `-O2`/`-O3`, close to C |
| Errors | at runtime | at compile time, with line numbers; runtime panics for bounds/div-by-zero/assert |

## Performance

On the development machine (arm64 macOS), with `tests/compiler/bench.yen` (recursive
`fib(32)`, a 5M sieve, and a 50M-iteration float loop):

| Build | Time |
|-------|------|
| `yenc -O3` | 0.21 s |
| Equivalent C, `clang -O2` | 0.19 s |

`fib(27)` alone: interpreter 33.5 s, `yenc` under 0.15 s (about 1000x faster).

String building: a chain of `+` on strings, and every `${...}` interpolation,
is joined with a single allocation, and integers are formatted without
printf. Building 3M strings like `"id-" + str(i) + "/" + str(i % 7) + "!"`
plus an interpolation takes 0.44 s (1.33 s before). Small arrays (up to
128 bytes of elements) live in the same allocation as their header, and
blocks of up to 256 bytes are recycled through per-thread free lists instead
of going back to malloc (disabled in sanitizer builds, so ASan/TSan still see
every use-after-free). With the pool, the string-building loop above takes
0.35 s. In allocation-heavy code
most of the remaining time is `malloc`/`free` itself; reference counting is
under a tenth of it.

## What `yenc` supports

See [COMPILER_QUICKSTART.md](COMPILER_QUICKSTART.md) for the full guide.

- Variables (`let` immutable, `var` mutable, `const`) with type inference
- Sized integers and floats with checked implicit widening and explicit `as`
- Generic (monomorphized) functions, default and named arguments, return
  type inference (including recursion)
- Structs with typed fields, methods, `init`, static methods, `impl` blocks,
  traits with required and default methods, and trait objects (`[Shape]`,
  `dyn Shape`) with dynamic dispatch over structs
- Growable bounds-checked arrays, strings, interpolation, slicing
- `if`/`while`/`do-while`/`loop`/`for`/`repeat`/`match`/`switch`/ternary,
  `break`/`continue`, block-scoped `defer`, `assert`
- Function types `fn(A, B) -> R`: lambdas and named functions as values that can be
  stored in arrays, maps and fields (type-erased, reference counted); fields
  holding functions can be called like methods
- Closures (capture by value) and functions as values, specialized and inlined;
  `map`/`filter`/`reduce`/`find`/`any`/`all`/`count`/`sort_by`/`flat_map`
- `Option<T>` and `Result<T, E>` with `?`, `??`, `unwrap`, `expect`, `unwrap_or`
- Enums with data (tagged unions), nested patterns, guards, struct patterns,
  and exhaustiveness checking for enums, `Option`, `Result` and `bool`
- String-keyed maps `{string: V}` (insertion ordered) and sets `Set<T>` for any
  element type (insertion ordered; the interpreter's `set_*` functions plus methods)
- Generics: `struct Stack<T>`, `struct Pair<A, B>`, `enum Tree<T>`, `class Box<T>`, `func first<T>(xs: [T])`,
  trait bounds (`<T: Shape + Named>`) checked at each instantiation,
  type arguments inferred from constructor arguments or annotations, or
  explicit (`Stack<int>(...)`); each instantiation is monomorphized
- Native standard library: JSON (`json_to_string`, typed `json_parse<T>` with
  generated encoders/decoders), files (`io_read_file`, `io_write_file`,
  `io_read_lines`, `fs_*`), OS (`os_exec`, `os_cwd`, `env_get`, ...), paths
  (`path_*`), extra strings (`str_pad_left`, `str_count`, ...), time,
  CSV (`csv_parse/parse_header/stringify/read/write`), test helpers (`test_describe/
  it/assert_eq/assert_neq/assert_true/assert_false/summary/reset`), terminal colors
  (`color_*`), regular expressions (`regex_match/search/find_all/replace/split/captures`,
  ECMAScript syntax), TCP sockets (`socket_tcp/bind/listen/accept/connect/
  send/recv/close`, UDP `socket_udp/send_to/recv_from`), dates (`datetime_now/
  format/parse/add/diff/year/month/day/hour/minute/second/weekday`) and HTTP
  (`http_server/_next/_respond/_close` with the
  built-in `HttpRequest` struct; `http_get/post/put/patch/delete/request`
  returning `HttpResponse`, through libcurl, linked only when used)
- Goroutines and typed channels: `go f(args)`, `go closure(args)`,
  `atomic(n)` (`Atomic`: get/set/add/sub/inc/dec/cas) and `mutex()` (`Mutex`:
  lock/unlock/try_lock),
  `chan<T>(cap)` / `Chan<T>`, `send`/`recv`/`try_recv`/`close_chan` (also as
  methods), `for v in ch`, `select` (recv/send/timeout/default), `wait_all()`, `sleep(ms)`; native threads with
  atomic reference counts once threads exist
- Tuples `(a, b)` with `t.0` access, tuple types `(int, string)`, multiple
  return values, `let (a, b) = ...`, `let [a, b] = array`, `for (i, x) in
  enumerate(xs)`, `zip`, and `for (key, value) in map`
- `throw`, `try`/`catch`/`finally`, multi-catch `catch (A | B as e)` and
  `try`/`finally` (see "Errors" below)
- Types of empty literals inferred from later uses: `var xs = []; xs.push(1);`
  makes `xs` an `[int]`; also `m[k] = v`, `m.set(k, v)` and `x = Some(...)`
- Classes: inheritance, dynamic dispatch, `super`, statics, properties,
  `priv`, abstract methods, data classes, operator overloading, `is`, `clone`
- Integer overflow checks (`-O0`/`--overflow-checks`), `checked_*`/`wrapping_*`
- DWARF debug info (`-g`) for `lldb`/`gdb`
- Automatic reference counting: no leaks, no GC, deterministic frees;
  `YEN_LEAKCHECK=1` and `YENC_SANITIZE=1` for verification
- `extern "C"` calls with C strings, opaque `ptr` values and structs passed by
  address; raw memory (`mem_alloc`, `mem_get_T`, `mem_set_T`); `os_args()`;
  `export` functions, library objects (`-c`), LLVM IR output
- `import` of other `.yen` files, and namespaced modules (`import "x.yen" as m;`
  then `m.f()`, `m.Type`) that keep each module's names apart
- Panics with source lines (exit code 101)

## Errors

`throw` raises a string. Errors propagate like in Swift: a function that can
let an error escape (found by a whole-program analysis) returns normally with
a thread-local error set, and each caller tests it after the call. Functions
that never throw pay nothing. On the way out, temporaries and variables are
released and `finally` blocks and `defer`s run, so error paths do not leak.

Inside a `try` block, or in a function that may throw, runtime errors become
catchable errors: index out of bounds, division by zero, integer overflow
(with checks on), `unwrap`/`expect` failures, `panic(...)`, failed `int(s)` /
`float(s)` conversions and missing map keys. Anywhere else they are panics
(exit code 101), as in Rust. An error that escapes a closure, or reaches the
top level, is a panic that reports the line of the `throw`.

## Known differences from the interpreter

- **Structs are value types** in `yenc`: `let b = a;` copies, and passing a
  struct to a function passes a copy. Methods still modify their receiver.
  In the interpreter, struct instances are shared references.
- **Arrays are shared references** in `yenc` (like Go/Java): `let b = a;`
  aliases the same array.
- **`int` is 64-bit** in `yenc` and 32-bit in the interpreter, so large
  values that overflow in the interpreter are exact in `yenc`.
- **`int ** int` is an `int`** in `yenc` (`2 ** 10 == 1024`), as documented
  in the tests. The interpreter returns a float.
- Enum values print as `Color.Green` in `yenc` and as their index in the
  interpreter.
- `None` prints as `None` in `yenc` and as `null` in the interpreter.
- Maps iterate in insertion order in `yenc`; the interpreter's order is unspecified.
- `try_recv` returns `Some(v)`/`None` in `yenc` and the bare value or `null`
  in the interpreter.
- Tuples print as `(1, a)` in `yenc` and as lists (`[1, a]`) in the interpreter,
  where they are lists at run time.
- Runtime error messages caught by `catch` are worded differently
  (`attempt to divide by zero` in `yenc`, `Division by zero.` in the interpreter).
  A runtime error in a function that cannot throw is a panic in `yenc` even
  inside a caller's `try`; the interpreter catches it.
- The function form `find(xs, f)` returns an `Option` in `yenc` but the bare
  item (or null) in the interpreter. The method form `xs.find(f)` returns an
  `Option` in both.
- A `match` that matches nothing panics in `yenc` and raises a runtime error in
  the interpreter. Non-exhaustive matches on enums/Option/Result don't compile.
- Memory is reference counted in `yenc` (deterministic, no GC). Every test
  program ends with zero live objects and runs clean under AddressSanitizer.

## Memory safety of `this`

A method called on an array element or a map value (`items[0].grow()`,
`m["k"].bump()`) works on the element in place. While it runs, the container
is borrowed, as with Rust's `RefCell`. If the method (or anything it calls)
pushes to, pops from, or removes a key from that same container, the program
panics with the line of the method call instead of leaving `this` dangling:

```
panic: an array grew while the method called at line 9 runs on one of its elements (`this` would dangle)
```

The borrow ends when the call returns or throws. Its cost is two increments
per such call, which does not show up in the benchmarks.

## Not supported yet

Spread arguments to functions that are not variadic (variadic functions
`func sum(...nums: int)`, `sum(...xs)`, array spread `[...a, x]` and
struct/class destructuring `let {a, b} = obj` are supported), mixed-type maps,
`lazy` class fields, and most interpreter-only modules. `yenc` stops with an explicit
error naming the feature. See [ROADMAP.md](ROADMAP.md).

## Testing

```bash
tests/run_compiler_tests.sh     # compiles, runs and checks tests/compiler/
tests/run_tests.sh              # interpreter suite
```
