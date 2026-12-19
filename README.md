# YEN Programming Language

<div align="center">

![YEN Logo](https://avatars.githubusercontent.com/u/209428205?s=200&v=4)

**A modern, expressive programming language**

[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)
[![C++17](https://img.shields.io/badge/C++-17-blue.svg)](https://en.cppreference.com/w/cpp/17)

</div>

---

## Quick Start

```bash
git clone https://github.com/yen-lang/Yen.git
cd Yen
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/yen tests/test_functions.yen      # the interpreter
./build/yenc tests/compiler/features.yen --run   # the native compiler
```

Dependencies: CMake, a C/C++ compiler, libcurl, and LLVM 17 for `yenc`
(found automatically in common locations, or pass `-DLLVM_DIR=.../lib/cmake/llvm`):

- Ubuntu/Debian: `sudo apt-get install cmake llvm-17-dev clang-17 libcurl4-openssl-dev zlib1g-dev libzstd-dev`
- macOS: `brew install llvm@17`

CI builds and runs both test suites on Linux (x86_64) and macOS.

Create `hello.yen`:

```yen
print "Hello, World!";
```

```bash
./yen hello.yen
```

## Features

```yen
// Variables
let name = "Alice";       // immutable
var count = 0;            // mutable

// Functions
func greet(name) {
    print "Hello, " + name;
}

// Lambdas
let square = |x| x * x;

// Pattern matching
match (score) {
    0..60 => print "F";
    60..80 => print "C";
    80..100 => print "A";
    _ => print "Invalid";
}

// Classes and structs
class Person {
    let name;
    let age;

    func greet() {
        print "I'm " + this.name;
    }
}

// Lists and iteration
var nums = [1, 2, 3, 4, 5];
for n in nums {
    print square(n);
}

// Defer, try/catch, ranges, destructuring, spread, pipes, and more
```

## Native Compiler (`yenc`)

The same code compiles to native machine code through LLVM, with static types
inferred for you, so the syntax stays simple:

```yen
struct Vec2 {
    x: float;
    y: float;
    func len() -> float { return sqrt(this.x * this.x + this.y * this.y); }
}

func max_of(a, b) { return a > b ? a : b; }   // generic: specialized per type

let small: u8 = 200;                          // i8..i64, u8..u64, f32, f64
print Vec2(3.0, 4.0).len();
print max_of(3, 9);
print max_of(2.5, 1.0);
```

```bash
./yenc program.yen -O3 -o program    # or: ./yenc program.yen --run
./yenc new myapp && cd myapp && ../yenc run   # projects: build, run, test, yen.toml
../yenc add mathx ../mathx                     # dependencies: local paths or git+URL#tag
```

- Static types with inference, sized integers, checked conversions
- Generic functions specialized per argument type (like C++ templates)
- Value-type structs with methods and traits, bounds-checked arrays and maps
- Zero-cost closures, `Option`/`Result` with `?`, enums with data, exhaustive `match`
- Rust-style panics with source lines; compile errors with line numbers
- Performance close to C (see [Compiler Status](docs/COMPILER_STATUS.md)), C FFI both ways
- Automatic reference counting (no GC, no leaks), `throw`/`try`/`catch`, tuples
- Generics (`struct Stack<T>`, `func first<T>`), goroutines and typed channels
- Native stdlib: typed JSON (`json_parse<Person>(text)`), files, OS, paths, time
- Editor support: `yenc lsp` (diagnostics, completion, hover types, go to definition, references, rename)
- Games and native apps through C libraries: `examples/snake_sdl.yen` and
  `examples/space_rocks_sdl.yen` (an asteroid shooter: entities, collisions,
  waves, particles, trait-based drawing) on SDL2
- Complete examples: `examples/todo_api.yen` (REST API with typed JSON, `--self-test`)
  `examples/wordfreq.yen` (command-line tool), `examples/line_editor.yen` (an `ed`-style
  editor), `examples/calc_interpreter.yen`
  (a small language: lexer, parser, AST enum, evaluator) and `examples/worker_pool.yen`
  (goroutines, channels, select, atomics and trait objects together)

See the [Compiler Quick Start](docs/COMPILER_QUICKSTART.md) and the
[Roadmap](docs/ROADMAP.md).

## Standard Library

| Module | Examples |
|--------|----------|
| **Math** | `math_sqrt`, `math_pow`, `math_random` |
| **String** | `str_split`, `str_upper`, `str_replace` |
| **Collections** | `list_sort`, `list_reverse`, `list_push` |
| **IO / FS** | `io_read_file`, `io_write_file`, `fs_exists` |
| **Time** | `time_now`, `time_sleep` |
| **Crypto** | `crypto_hash`, `crypto_random_bytes` |
| **Encoding** | `encoding_base64_encode`, `encoding_hex_encode` |
| **Log** | `log_info`, `log_warn`, `log_error` |
| **Env / Process** | `env_get`, `process_exec` |

## Documentation

- [Quick Start Guide](docs/QUICKSTART.md)
- [Language Syntax](docs/SYNTAX.md)
- [Standard Library](docs/STDLIB.md)
- [Using Yen](docs/USING_YEN.md)
- [Native Compiler](docs/COMPILER_QUICKSTART.md)
- [Roadmap](docs/ROADMAP.md)

## Testing

```bash
bash tests/run_tests.sh            # interpreter
bash tests/run_compiler_tests.sh   # native compiler
```

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

## License

[MIT License](LICENSE)
