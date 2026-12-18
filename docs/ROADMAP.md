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

- **Explicit generics** where inference isn't enough: `func first<T>(xs: [T]) -> T`,
  generic structs `struct Pair<A, B>`
- **Trait bounds and dynamic dispatch**: `impl Display` statically, `dyn Display`
  through vtables
- **Tuples** (`zip`, `enumerate`, multiple return values) and destructuring
- Lower `try`/`catch` onto `Result` so existing interpreter code compiles

## Phase 3: memory safety without a GC

- **Ownership and moves** for heap values (strings, arrays, structs that own
  them): values are freed when their owner goes out of scope (RAII / `drop`)
- **Borrowing**: `&T` and `&mut T` parameters with a borrow checker that
  rejects dangling references and aliasing mutation, so we get Rust's safety
  without lifetime annotations in common cases
- **Overflow checks** in debug builds (`-O0`), wrapping in release, plus
  `wrapping_add` / `checked_add` helpers
- `unsafe` blocks and raw pointers for FFI

## Phase 4: concurrency and tooling

- `go` / `spawn` on native threads, channels, `Send`/`Sync`-style checks
- Debug info (`-g`, DWARF line tables) so `lldb`/`gdb` work on YEN programs
- A package manager and build tool (`yen build`, `yen test`, `yen.toml`)
- A language server for editors
- Port the interpreter stdlib modules (`os`, `fs`, `net`, `json`, `regex`)
  to the native runtime

## Phase 5: one language, one semantics

- Move the interpreter onto the same type checker so both modes accept the
  same programs and behave identically (value structs, 64-bit `int`)
- A bytecode VM / JIT for the interactive mode
