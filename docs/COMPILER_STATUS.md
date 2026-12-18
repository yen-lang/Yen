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

## What `yenc` supports

See [COMPILER_QUICKSTART.md](COMPILER_QUICKSTART.md) for the full guide.

- Variables (`let` immutable, `var` mutable, `const`) with type inference
- Sized integers and floats with checked implicit widening and explicit `as`
- Generic (monomorphized) functions, default and named arguments, return
  type inference (including recursion)
- Structs with typed fields, methods, `init`, static methods, `impl` blocks,
  traits with required and default methods
- Growable bounds-checked arrays, strings, interpolation, slicing
- `if`/`while`/`do-while`/`loop`/`for`/`repeat`/`match`/`switch`/ternary,
  `break`/`continue`, block-scoped `defer`, `assert`
- Closures (capture by value) and functions as values, specialized and inlined;
  `map`/`filter`/`reduce`/`find`/`any`/`all`/`count`/`sort_by`/`flat_map`
- `Option<T>` and `Result<T, E>` with `?`, `??`, `unwrap`, `expect`, `unwrap_or`
- Enums with data (tagged unions), nested patterns, guards, struct patterns,
  and exhaustiveness checking for enums, `Option`, `Result` and `bool`
- String-keyed maps `{string: V}` (insertion ordered)
- Classes: inheritance, dynamic dispatch, `super`, statics, properties,
  `priv`, abstract methods, data classes, operator overloading, `is`, `clone`
- Integer overflow checks (`-O0`/`--overflow-checks`), `checked_*`/`wrapping_*`
- DWARF debug info (`-g`) for `lldb`/`gdb`
- Automatic reference counting: no leaks, no GC, deterministic frees;
  `YEN_LEAKCHECK=1` and `YENC_SANITIZE=1` for verification
- `extern "C"` calls, `export` functions, library objects (`-c`), LLVM IR output
- `import` of other `.yen` files
- Panics with source lines (exit code 101)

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
- The function form `find(xs, f)` returns an `Option` in `yenc` but the bare
  item (or null) in the interpreter. The method form `xs.find(f)` returns an
  `Option` in both.
- A `match` that matches nothing panics in `yenc` and raises a runtime error in
  the interpreter. Non-exhaustive matches on enums/Option/Result don't compile.
- Memory is reference counted in `yenc` (deterministic, no GC). Every test
  program ends with zero live objects and runs clean under AddressSanitizer.

## Not supported yet

`try`/`catch`, `go`, tuples, spread, destructuring, mixed-type maps, `lazy`
class fields, and most interpreter-only modules. `yenc` stops with an explicit
error naming the feature. See [ROADMAP.md](ROADMAP.md).

## Testing

```bash
tests/run_compiler_tests.sh     # compiles, runs and checks tests/compiler/
tests/run_tests.sh              # interpreter suite
```
