# LLVM Setup Guide for YEN Compiler

## Overview
YEN compiler (`yenc`) requires LLVM for AOT (Ahead-of-Time) compilation to native executables.

## Installation

`yenc` is built against **LLVM 17**. CMake looks in `/usr/local/llvm-17`,
`/opt/homebrew/opt/llvm@17`, `/usr/local/opt/llvm@17` and `/usr/lib/llvm-17`;
anything else is passed with `-DLLVM_DIR=<prefix>/lib/cmake/llvm`.

### macOS

```bash
brew install llvm@17 sdl2       # sdl2 only for the game examples
cmake -S . -B build -DLLVM_DIR="$(brew --prefix llvm@17)/lib/cmake/llvm"
```

### Ubuntu / Debian

```bash
sudo apt-get install cmake llvm-17-dev clang-17 libcurl4-openssl-dev zlib1g-dev libzstd-dev libsdl2-dev
cmake -S . -B build -DLLVM_DIR=/usr/lib/llvm-17/lib/cmake/llvm
```

### Other systems

Download LLVM 17 from https://github.com/llvm/llvm-project/releases and
pass its `lib/cmake/llvm` directory as `LLVM_DIR`. Windows is not supported yet.

## Verification
```bash
llvm-config --version
# Should output: 17.x.x or later
```

## Build Configuration
Once LLVM is installed, CMake will automatically detect it and enable the compiler build.

## Status
- **Interpreter (`yen`)**: works without LLVM
- **Compiler (`yenc`)**: needs LLVM 17 at build time; the programs it produces
  need only the C library (plus libcurl or SDL2 when they use them)

## After installing
1. `cmake --build build -j`
2. `./build/yenc tests/compiler/features.yen --run`
3. `bash tests/run_compiler_tests.sh`
