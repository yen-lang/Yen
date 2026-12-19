# YEN Roadmap: a systems language with simple syntax

Goal: keep YEN's small, readable syntax while giving it the performance and
guarantees of C++ and Rust. The native compiler (`yenc`) is the center of
that work; the interpreter stays the fast path for scripting.

## Phase 1: a real native compiler (done)

- Statically typed LLVM backend with type inference
- Sized integers (`i8`…`u64`), `f32`/`f64`, checked widening, explicit `as`
- Generic functions specialized per argument types (monomorphization)
- Structs as value types with methods, `init`, `impl` blocks and traits
- Bounds-checked growable arrays, strings, interpolation
- Full control flow, `match` with ranges and guards, block-scoped `defer`
- Rust-style panics with source lines; compile errors with line numbers
- Real optimization pipeline (`-O1`…`-O3`, `--native`), C FFI in both directions
- Compiler test suite (`tests/run_compiler_tests.sh`)

## Phase 2: expressiveness (done)

- **Closures**: lambdas capture by value, are specialized per argument types
  and inlined; named functions are values too
- **`Option<T>` / `Result<T, E>`** with `?` propagation, `??` and `unwrap`
  family, in both the compiler and the interpreter
- **Enums with data** (tagged unions), nested patterns, guards, struct
  patterns, and exhaustiveness checking
- **Maps** `{string: V}` with insertion-ordered iteration
- Higher-order array methods (`map`, `filter`, `reduce`, `find`, `sort_by`, ...)

## Phase 2b: remaining expressiveness

Done: **classes** (reference types with inheritance, closed-world dynamic
dispatch that works with generic methods, `super`, statics, properties,
`priv`, abstract methods, data classes, operator overloading, `is`).

Done: **explicit generics**: `func first<T>(xs: [T]) -> T`, generic structs
`struct Pair<A, B>` with methods, inferred or explicit type arguments.

Done: generic enums (`enum Tree<T>`) and generic classes (`class Box<T>`),
including inheritance (`class Scores extends Collection<int>`).
Done: **trait objects** for structs (`[Shape]`, `dyn Shape`), boxed and
dispatched over the implementing structs.

Done: **trait bounds** on generic parameters (`func show<T: Shape + Named>`).

Done: **tuples** (`(a, b)`, `t.0`, `(int, string)` types, multiple return
values, `zip`/`enumerate`, `for (k, v) in map`) and **destructuring**;
**`throw`/`try`/`catch`/`finally`** with Swift-style zero-cost propagation
for non-throwing code; **inference from later uses** for `[]`, `{}`, `None`.

## Phase 3: memory safety without a GC

Done:
- **Automatic reference counting** for strings, arrays and maps; aggregates
  (structs, Option, Result, enums, closures) retain/release their contents
  through generated glue. Deterministic frees, no GC, no leaks: YEN's types
  cannot form reference cycles.
- Ownership rules in the compiler: statement temporaries, moves into storage,
  borrowed parameters (owned only when modified), scope unwinding on
  return/break/continue/`?`/defer.
- `YEN_LEAKCHECK=1` live-object report and `YENC_SANITIZE=1` (AddressSanitizer);
  the test suite requires zero live objects.
- **Overflow checks** at `-O0` (Rust semantics), wrapping in release,
  `checked_*` / `wrapping_*` methods; `MIN / -1` always checked.
- **Debug info**: `-g` emits DWARF (functions, lines, local variables).

Next:
- Static borrow checking, to report at compile time what is checked at run
  time today: done, a method running on an array element or map value
  borrows the container (like Rust's `RefCell`), and growing, shrinking or
  removing from it meanwhile panics with the line of the call
- Copy-on-write / uniqueness optimizations to skip retain/release when a value
  is provably unique
- `unsafe` blocks and raw pointers for FFI

## Phase 4: concurrency and tooling

Done: **goroutines and typed channels** in `yenc` (`go`, `chan<T>`,
`for v in ch`, `wait_all`), atomic reference counts once threads start,
ThreadSanitizer builds (`YENC_SANITIZE=thread`).

- `Send`/`Sync`-style checks (today a value shared between goroutines and mutated by both is a data race, as in Go), done: atomics, mutexes and `select`
- Debug info for structs, arrays and maps (today: numbers, bools, strings)
- Debug info for generic instantiations; done: exact integer literals up to u64 max
- A hosted public registry index for the community; done: name-based
  `yenc add`/`yenc search` over a configurable index, semver
  ranges on git tags with `yen.lock`, namespaced
  modules (`import "x" as m`), the project tool
  `yenc new/build/run/test/check/clean`, and path/git dependencies in
  `yen.toml` (`yenc add/deps/update`)
- Done: `yenc fmt` (formatter with `--check`), CI on Linux and macOS, a
  small-object pool for the runtime
- Language server: workspace-wide rename for files that are not open; done:
  `yenc lsp` with diagnostics, completion, hover with inferred types,
  go-to-definition, and scope-aware references and rename
- The interpreter's `event_*` module returns callbacks for the caller to run;
  typed code uses `fn(...)` values instead (an emitter is a few lines, see
  SYNTAX.md); done: testing helpers, CSV,
  colors, sets (`Set<T>`), `json` (typed), `fs`, `os`, `path`, strings, time,
  `regex`, TCP and UDP sockets, HTTP server and client, `datetime`

## Phase 5: one language, one semantics

- Move the interpreter onto the same type checker so both modes accept the
  same programs and behave identically (value structs, 64-bit `int`)
- A bytecode VM / JIT for the interactive mode
