# YEN Quick Start Guide

## 1. Build

```bash
git clone https://github.com/yen-lang/Yen.git
cd Yen
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

This produces two programs:

- `build/yen`: the interpreter (no LLVM needed), with a REPL when run without arguments
- `build/yenc`: the native compiler and project tool (needs LLVM 17, see [LLVM_SETUP.md](LLVM_SETUP.md))

## 2. Hello, world

```yen
// hello.yen
let name = "world";
print "Hello, ${name}!";
```

```bash
./build/yen hello.yen            # run with the interpreter
./build/yenc hello.yen --run     # compile to a native binary and run it
./build/yenc hello.yen -O3 -o hello && ./hello
```

## 3. The essentials

```yen
let x = 10;                 // immutable
var total = 0;              // mutable
let pi: float = 3.14;       // optional type annotation

func add(a: int, b: int) -> int { return a + b; }
func twice(f: fn(int) -> int, v: int) -> int { return f(f(v)); }
print twice(|n| n * 3, 2);  // 18

struct Point { x: float; y: float; }
let p = Point(1.0, 2.0);

for i in 0..5 { total += i; }
let names = ["ana", "bo"];
for n in names { print upper(n); }

match (total) {
    0 => print "zero";
    1..20 => print "small";
    _ => print "big";
}

func safe_div(a: int, b: int) -> Result<int, string> {
    if (b == 0) { return Err("division by zero"); }
    return Ok(a / b);
}
match (safe_div(10, 2)) {
    Ok(v) => print v;
    Err(e) => print "error: " + e;
}
```

## 4. A project

```bash
./build/yenc new myapp
cd myapp
../build/yenc run          # build and run src/main.yen
../build/yenc test         # run tests/*.yen
../build/yenc fmt src/main.yen
```

## 5. Next steps

- [Language syntax](SYNTAX.md): every feature with examples
- [Compiler quick start](COMPILER_QUICKSTART.md): types, generics, concurrency, C interop, projects
- [Standard library](STDLIB.md)
- `examples/`: games (SDL2), a REST API, command-line tools, an interpreter and an editor written in YEN
