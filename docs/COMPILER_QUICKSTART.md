# YEN Native Compiler (`yenc`) Quick Start

`yenc` compiles YEN to native machine code through LLVM. The same source runs
in the interpreter (`yen`) for quick iteration and compiles with `yenc` when
you need C-level speed.

## Build

`yenc` is built automatically when CMake finds LLVM 17 (see
[LLVM_SETUP.md](LLVM_SETUP.md)):

```bash
mkdir -p build && cd build
cmake ..
make            # builds yen and yenc
```

`yenc` links executables with the system C compiler (`cc`). Set `YENC_CC` to
use another one.

## First program

```yen
// hello.yen
func fib(n: int) -> int {
    if (n < 2) { return n; }
    return fib(n - 1) + fib(n - 2);
}

let name = "YEN";
print "Hello from ${name}!";
print fib(30);
```

```bash
./yenc hello.yen -o hello && ./hello
./yenc hello.yen --run          # compile and run in one step
```

## Options

| Option | Meaning |
|--------|---------|
| `-o <file>` | Output file (default `a.out`) |
| `--run [args...]` | Compile to a temporary file and run it |
| `-O0` … `-O3` | Optimization level (default `-O2`); `--opt=N` also works |
| `--native` | Tune for the host CPU (like `-march=native`) |
| `-c` | Emit an object file (`.o`) for linking with C/C++ |
| `--emit-llvm` | Emit LLVM IR (`.ll`) |
| `--type-check` | Check the program (types, mutability, names) without emitting code |
| `-l<lib>`, `-L<dir>` | Extra linker flags |
| `-v` | Verbose output |

## The type system in one page

YEN keeps its simple, annotation-light syntax. `yenc` infers a concrete machine
type for every value and checks the program before it runs.

```yen
let count = 10;          // int (64-bit)
let ratio = 0.5;         // float (64-bit)
let tag = "a";           // string
let ok = true;           // bool
let xs = [1, 2, 3];      // [int]

let small: u8 = 200;     // sized integers: i8 i16 i32 i64 u8 u16 u32 u64
let f: f32 = 1.5;        // f32 / f64 (float = f64)
let empty: [string] = [];
```

Rules:

- `let` bindings are immutable; `var` bindings are mutable. Reassigning a `let`
  is a compile error.
- Implicit conversions only widen (`i32 -> i64`, `int -> float`, `f32 -> f64`).
  Narrowing needs `as`: `big as i32`, `3.9 as int`, `300 as u8` (wraps, like Rust).
- Integer literals take the type of the other operand: with `x: u8`, `x + 1` is a
  `u8`. A literal that doesn't fit its type is an error: `let b: u8 = 256;`.
- `int / int` is integer division. Dividing by zero panics.

### Generic functions

A function without parameter annotations is generic. Each distinct set of
argument types gets its own specialized native function, like a C++ template:

```yen
func max_of(a, b) { return a > b ? a : b; }

print max_of(3, 9);             // int version
print max_of(2.5, -1.0);        // float version
print max_of("apple", "pear");  // string version
```

Return types are inferred, including for recursive functions. Annotate
(`-> int`) when you want a fixed signature or the inference can't decide.

### Structs (value types) with methods

```yen
struct Vec2 {
    x: float;
    y: float;

    func len() -> float { return sqrt(this.x * this.x + this.y * this.y); }
    func scale(k: float) { this.x *= k; this.y *= k; }
}

impl Vec2 {                            // more methods, Rust style
    func zero() -> Vec2 { return Vec2(0.0, 0.0); }   // static: Vec2.zero()
}

var v = Vec2(3.0, 4.0);                // positional constructor
let w = Vec2(x: 1.0, y: 2.0);          // or named fields
v.scale(2.0);
print v;                               // Vec2(x: 6.0, y: 8.0)
print v.len();
```

- Struct fields need types for native compilation.
- If a struct defines `func init(...)`, `Name(args)` calls it.
- Structs are laid out like C structs and copied by value. Methods receive
  `this` by reference, so they can modify the receiver.
- `impl Trait for Struct { ... }` checks required trait methods and pulls in
  trait default methods.

### Arrays

`[T]` is a growable, bounds-checked array:

```yen
var nums = [5, 3, 8];
nums.push(1);
nums.sort();
print nums;            // [1, 3, 5, 8]
print len(nums);       // 4
print nums[10];        // panic: index out of bounds: the len is 4 but the index is 10
```

Methods: `push`, `pop`, `len`/`length`, `is_empty`, `first`, `last`,
`contains`, `sort` (int/float/string), `reverse`, `join` (string arrays),
`slice(a, b)`, `copy`. `x in arr` tests membership and `arr[a:b]` slices.

### Strings

Immutable UTF-8 byte strings: `+` concatenation (other types are converted
automatically), `${...}` interpolation, comparisons, `s[i]`, `s[a:b]`, and the
methods `len`, `upper`, `lower`, `trim`, `contains`, `starts_with`,
`ends_with`, `find`, `replace`, `split`, `chars`, `repeat`, `to_int`,
`to_float`.

### Control flow

`if`/`else`, `while`, `do { } while`, `loop`, `for x in array`,
`for i in 0..n`, `for i in 0..=n`, `for i in range(a, b, step)`,
`repeat n as i { }`, `break`/`continue`, `match` (literals, ranges, `|`,
bindings, `when` guards, `_`), `switch`, ternary `?:`, `defer`
(runs when the enclosing block exits, including on `return`/`break`), and
`assert(cond, "msg")`.

### Panics

Runtime errors stop the program with a message, the source line and exit code
101, like Rust: index out of bounds, division by zero, failed `assert`, `pop()`
on an empty array, invalid string-to-number conversion, `panic("msg")` and
`throw`.

## Interoperating with C

Call C functions through `extern "C"`:

```yen
extern "C" {
    func puts(s: *const char) -> i32;
    func abs(x: i32) -> i32;
}
puts("hello from libc");
```

Expose YEN functions to C with `export` (all parameters must be annotated) and
build an object file:

```yen
// mathlib.yen
export func dot3(ax: f64, ay: f64, az: f64, bx: f64, by: f64, bz: f64) -> f64 {
    return ax * bx + ay * by + az * bz;
}
```

```bash
yenc mathlib.yen -c -o mathlib.o
cc main.c mathlib.o -o app        # main.c declares: double dot3(double, ...);
```

A file with no top-level statements compiles to a library object with no
`main`.

## Modules

`import "lib/geometry.yen";` pulls the module's declarations (functions,
structs, impls, enums) into the program. Paths are resolved relative to the
importing file, then to the working directory.

## Not supported by `yenc` yet

These features still need the interpreter. `yenc` reports a clear error when
it meets them:

- `class` (use `struct` + methods), inheritance
- lambdas/closures and functions as values
- maps/dictionaries, `None`/`Option`/`Result`
- `try`/`catch` (errors panic), `go`
- enums with data
- most of the interpreter's runtime modules (`net`, `os`, `regex`, `json`, ...)

See [ROADMAP.md](ROADMAP.md) for the plan.
