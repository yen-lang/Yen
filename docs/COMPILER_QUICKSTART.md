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
| `-g` | Debug info (DWARF) so `lldb`/`gdb` show YEN source lines and variables |
| `--overflow-checks` / `--no-overflow-checks` | Panic on integer overflow (default: on at `-O0`) |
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

### Classes

Classes are reference types: objects live on the heap (reference counted),
and every variable holding one shares it, exactly as in the interpreter.

```yen
class Animal {
    let name;
    let sound = "...";
    func init(name) { this.name = name; }
    func speak() { return this.name + " says " + this.sound; }
}

class Dog extends Animal {
    func init(name) { super.init(name); this.sound = "Woof!"; }
    func speak() { return super.speak() + "!"; }
}

let pets = [Dog("Rex"), Animal("Generic")];   // [Animal]
for p in pets { print p.speak(); }            // dynamic dispatch
print pets[0] is Dog;                          // true
```

- Field types come from annotations (`let name: string;`), defaults
  (`let count = 0;`) or what `init` assigns for the arguments of the first
  construction. Fields whose type can't be determined that way need an
  annotation; the error says which.
- Supported: `extends`, `super.init`/`super.method()`, overriding with dynamic
  dispatch (generic methods included: dispatch is a switch over the program's
  classes), subclass-to-base conversion (`[Dog(..), Cat(..)]` is `[Animal]`),
  `is`, `static let`/`static func`, `get`/`set` properties, `priv` (checked at
  compile time), abstract methods (`func area();`, checked at construction),
  `data class` (positional constructor, printing, `==` by value), `toString()`,
  operator overloading (`__add`, `__sub`, `__mul`, `__div`, `__mod`, `__eq`,
  `__lt`, `__gt`; structs too), `clone()`, and traits (`class X impl T`).
- Not yet: `lazy` fields, iterable protocol, `__cmp`.

### Closures and higher-order functions

Lambdas capture the variables they use **by value** (a snapshot, as in the
interpreter). Like generic functions, each lambda is specialized for the
argument types it is called with and inlined, so `xs.map(|x| x * 2)`
compiles to the same vectorized loop as a hand-written one.

```yen
let factor = 3;
let scale = |x| x * factor;
print scale(7);                          // 21

func make_adder(n: int) { return |x| x + n; }
let add5 = make_adder(5);                // closures can outlive their scope
print add5(10);                          // 15

func twice(f, x) { return f(f(x)); }     // functions accept lambdas...
func inc(n: int) -> int { return n + 1; }
print twice(inc, 1);                     // ...and named functions: 3

let words = ["pear", "fig", "banana"];
print words.filter(|w| w.length() > 3).map(|w| w.upper());
print words.sort_by(|w| w.length());     // [fig, pear, banana]
print [1, 2, 3].reduce(0, |acc, x| acc + x);
let ping = || "pong";                    // no parameters
```

Array methods taking a function: `map`, `filter`, `reduce(init, f)`,
`each`, `find` (returns an `Option`), `any`, `all`, `count`, `sort_by`
(stable, returns a sorted copy), `flat_map`. The function forms
`map(xs, f)`, `filter(xs, f)`, `reduce(xs, init, f)` work too.

Assigning to a captured variable inside a lambda is a compile error, because
the lambda only has a copy.

### Option and Result

There is no `null` in compiled code. A value that may be missing is an
`Option<T>`; an operation that may fail returns a `Result<T, E>`.

```yen
func parse_age(s: string) -> Result<int, string> {
    if (s.length() == 0) { return Err("empty input"); }
    return Ok(s as int);
}

func older(a: string, b: string) -> Result<int, string> {
    let x = parse_age(a)?;          // `?` returns the Err early
    let y = parse_age(b)?;
    return Ok(x > y ? x : y);
}

match (older("31", "")) {
    Ok(age) => print "oldest: ${age}";
    Err(e) => print "error: ${e}";   // error: empty input
}

let found: Option<int> = [4, 7, 9].find(|x| x > 5);
print found;                        // Some(7)
print found ?? 0;                   // 7
print found.unwrap();               // panics if None
```

Methods: `is_some`, `is_none`, `is_ok`, `is_err`, `unwrap`, `expect(msg)`,
`unwrap_or(default)`, `unwrap_err`. `opt == None` works. `None` needs a known
type: a return type, a parameter type or an annotation such as
`let x: Option<int> = None;`.

### Enums with data and pattern matching

```yen
enum Shape {
    Circle(radius: float),
    Rect(w: float, h: float),
    Dot,
}

func area(s: Shape) -> float {
    var a = 0.0;
    match (s) {
        Shape.Circle(r) => a = 3.14159 * r * r;
        Shape.Rect(w, h) when w == h => a = w * w;
        Shape.Rect(w, h) => a = w * h;
        Shape.Dot => a = 0.0;
    }
    return a;
}
print area(Shape.Rect(3.0, 4.0));     // 12.0
print Shape.Circle(1.5);              // Shape.Circle(1.5)
```

Enums with data are tagged unions (a tag plus the largest variant's payload).
Variant fields need types. `match` on an enum, `Option`, `Result` or `bool`
must cover every case (or use `_`), otherwise compilation fails with the missing
cases listed. Patterns can nest (`Some(Shape.Circle(r))`), combine with `|`,
add `when` guards, and destructure structs (`Point { x, y }`).

### Maps

`{string: V}` is a hash map with string keys that iterates in insertion order:

```yen
var ages = {"ana": 31, "bia": 27};
ages["caio"] = 40;
ages["ana"] += 1;
print ages;                         // {ana: 32, bia: 27, caio: 40}
print ages.get("zed");              // None
print "bia" in ages;                // true
for name in ages { print name; }
let empty: {string: [int]} = {};
```

Methods: `len`, `is_empty`, `has`, `get` (an `Option`), `get_or(k, default)`,
`set`, `remove`, `keys`, `values`. Reading a missing key with `m[k]` panics.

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

### Memory management

`yenc` frees memory automatically and deterministically, without a garbage
collector. Strings, arrays and maps are reference counted, like Swift's ARC:
an object is freed the moment its last reference goes away (end of scope,
reassignment, removal from a collection). YEN's types cannot form reference
cycles, so this frees everything; numbers, bools and structs of numbers never
touch the heap and cost nothing.

| Type | Semantics |
|------|-----------|
| numbers, `bool`, structs, enums, `Option`, `Result` | values: assignment and calls copy |
| `string` | immutable, shared |
| `[T]`, `{string: V}` | shared references: `let b = a;` aliases the same array |

Check a program for leaks and memory errors:

```bash
YEN_LEAKCHECK=1 ./program            # prints "yen leak check: 0 live object(s)" at exit
YENC_SANITIZE=1 yenc program.yen -O0  # links with AddressSanitizer
```

A loop building 10 million strings peaks at 1.6 MB of memory.

### Integer overflow

Like Rust: at `-O0` (or with `--overflow-checks`) `+ - *`, `++`/`--` and
shifts panic on overflow; optimized builds wrap. `MIN / -1` always panics.
Ask for the behavior you want explicitly:

```yen
let x: u8 = 250;
print x.checked_add(10);     // None
print x.wrapping_add(10);    // 4
print (300 as u8);           // 44: `as` truncates
```

`checked_add/sub/mul` return an `Option`; `wrapping_add/sub/mul` wrap.

### Debugging

```bash
yenc program.yen -g -O0 -o program
lldb ./program
(lldb) breakpoint set --file program.yen --line 12
(lldb) run
(lldb) frame variable          # YEN locals: numbers, bools, strings
```

### Panics

Runtime errors stop the program with a message, the source line and exit code
101, like Rust: index out of bounds, division by zero, integer overflow (at
`-O0`), failed `assert`, `unwrap()` on `None`/`Err`, a missing map key, `pop()`
on an empty array, invalid string-to-number conversion, `panic("msg")` and
`throw`.

## Example applications

- `examples/todo_api.yen`: a REST API (typed JSON with `json_parse<T>`, routes
  matched with regex, errors as HTTP statuses). `./todo_api --self-test` starts
  it on a free port and checks every route with the HTTP client.
- `examples/wordfreq.yen`: a command-line tool (`--top N`, `--min N`, `--json`,
  exit code 2 on bad usage).
- `examples/line_editor.yen`: `yed`, an `ed`-style line editor (print, insert,
  change, delete, regex search and replace, undo, write).
- `examples/calc_interpreter.yen`: an expression language written in YEN (a
  tokenizer, a recursive-descent parser building an AST enum, an evaluator
  with Result and `?` errors, variables kept in a session object).
- `examples/worker_pool.yen`: jobs of different kinds (trait objects) run by a
  pool of goroutines; results over a channel, a `select` with a timeout,
  atomics and a mutex.
- `examples/snake_sdl.yen` and `examples/space_rocks_sdl.yen`: games on SDL2
  (Space Rocks has ships, bullets, splitting rocks and particles drawn through
  one `Drawable` trait list). Both take a frame count to play themselves.

## Projects: `yenc new`, `build`, `run`, `test`

```bash
yenc new myapp          # yen.toml, src/main.yen, src/lib.yen, tests/
cd myapp
yenc run                # debug build (-O0, overflow checks) and run
yenc run -- a b         # pass arguments to the program
yenc build --release    # -O3 build in build/release/myapp
yenc test               # compile and run tests/*.yen
yenc check              # type-check only
yenc clean              # remove build/
```

`yen.toml`:

```toml
[package]
name = "myapp"
version = "0.1.0"
entry = "src/main.yen"

[build]
libs = ["SDL2"]                  # linked with -l
lib_dirs = ["/opt/homebrew/lib"] # searched with -L
native = false                   # -march=native for release builds
```

A test passes when it exits with code 0 (a failed `assert`/`assert_eq` panics
with 101) and, if `tests/<name>.expected` exists, prints exactly that.

### Dependencies

```toml
[dependencies]
mathx = "../mathx"                                    # a local project
utils = "git+https://github.com/me/utils.git#v1.0"    # git, optional tag/branch
```

```bash
yenc add mathx ../mathx     # writes the line above
yenc deps                   # shows what each name resolves to
yenc update                 # re-fetches git packages
```

A git reference that looks like a version range picks the newest matching tag:
`#^1.2` (1.2.0 up to, not including, 2.0.0), `#~1.2` (1.2.x), `#>=1.0`, `#1.4`
(any 1.4.x), `#1.4.2` or `#*`. The chosen tag is written to `yen.lock`, so
builds stay reproducible until `yenc update` re-resolves; commit `yen.lock`.

With a registry, packages are added by name. A registry is an index file
(`index.toml` with a `[packages]` table of `name = "git+URL"`), local or in a
git repository:

```toml
[registry]
index = "git+https://github.com/me/yen-registry"   # or a path to index.toml
```

```bash
yenc search json          # names in the index
yenc add json             # adds json = "git+URL#^<newest major.minor>"
```

`YEN_REGISTRY` overrides the index for one command.

`import "mathx";` loads the package's library file: `lib` in its `yen.toml`
(`yenc new` sets `lib = "src/lib.yen"`), else `src/lib.yen`, `lib.yen` or
`<name>.yen`. Dependencies of dependencies are resolved too, and imports
inside a package are relative to the importing file. Git packages are cloned
once into `~/.yen/packages` (or `$YEN_HOME/packages`).

## Formatting: `yenc fmt`

```bash
yenc fmt src/*.yen          # rewrite files in the standard layout
yenc fmt --check src/*.yen  # CI: list unformatted files, exit 1 if any
```

The formatter re-indents by nesting (4 spaces), trims trailing whitespace,
collapses blank lines, and ends files with one newline. Strings, comments and
multi-line string contents are never changed.

## Editor support: `yenc lsp`

`yenc lsp` is a Language Server: diagnostics from the compiler as you type,
completion (keywords, builtins, names declared in the file), hover (the inferred
type of variables and the inferred signature of functions), go to definition,
find references and rename (scope-aware: a local changes only inside its
function, a global everywhere except where a local shadows it; uses inside
`${...}` included; across open files). Point any LSP client at it for `*.yen` files.

Neovim (`init.lua`):

```lua
vim.filetype.add({ extension = { yen = "yen" } })
vim.api.nvim_create_autocmd("FileType", { pattern = "yen", callback = function()
  vim.lsp.start({ name = "yenc", cmd = { "yenc", "lsp" }, root_dir = vim.fs.root(0, { "yen.toml", ".git" }) })
end })
```

VS Code: use a generic LSP client extension and set its command to
`yenc lsp` for the `yen` language.

## Interoperating with C

Call C functions through `extern "C"`:

```yen
extern "C" {
    func puts(s: *const char) -> i32;
    func abs(x: i32) -> i32;
}
puts("hello from libc");
```

Pointer parameters: `*const char` / `*char` take a YEN string (a returned C
string is copied into a YEN string). Every other pointer (`*mut void`,
`*const T`) is an opaque `ptr`, which the program can store, compare and
pass back. A struct with only number/bool fields passed to a `*T` parameter
goes by address, so C sees the same layout:

```yen
struct Rect { x: i32; y: i32; w: i32; h: i32; }
extern "C" {
    func SDL_CreateWindow(title: *const char, x: i32, y: i32, w: i32, h: i32, flags: u32) -> *mut void;
    func SDL_RenderFillRect(r: *mut void, rect: *const Rect) -> i32;
}
SDL_RenderFillRect(renderer, Rect(10, 10, 32, 32));
```

Raw memory for C buffers: `mem_alloc(bytes) -> ptr` (zeroed), `mem_free(p)`,
`mem_get_T(p, offset)` / `mem_set_T(p, offset, value)` for `T` in
`i8`..`u64`, `f32`, `f64`, `ptr`, and `null_ptr()` / `is_null(p)`.
`os_args()` returns the command-line arguments as `[string]`.

[`examples/snake_sdl.yen`](../examples/snake_sdl.yen) is a complete game
written this way: Snake on SDL2 in about 250 lines of YEN.

```bash
yenc examples/snake_sdl.yen -O2 -L/opt/homebrew/lib -lSDL2 -o snake && ./snake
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

- `lazy` class fields, the iterable protocol, `__cmp`
- `try`/`catch` (use `Result` and `?`; `throw` panics), `go`
- tuples (`zip`, `enumerate`), spread `...`, destructuring `let [a, b] = ...`
- maps with mixed value types (all values of a map share one type)
- most of the interpreter's runtime modules (`net`, `os`, `regex`, `json`, ...)

See [ROADMAP.md](ROADMAP.md) for the plan.
