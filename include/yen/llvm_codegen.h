#ifndef LLVM_CODEGEN_H
#define LLVM_CODEGEN_H

#pragma once
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "yen/ast.h"
#include "yen/type_checker.h"

namespace yen {

#ifdef HAVE_LLVM

class CodeGenImpl;

// ============================================================================
// LLVM CODE GENERATOR
//
// Compiles a YEN program to native code. The generator is statically typed:
//   * every value has a concrete machine type (i8..i64, u8..u64, f32/f64,
//     bool, string, struct, [T]);
//   * types of `let`/`var` and of function results are inferred, so the
//     source keeps the simple, annotation-free syntax;
//   * functions without parameter annotations are generic: each distinct set
//     of argument types produces its own specialized native function, like a
//     C++ template, so `add(1, 2)` and `add(1.5, 2.5)` both run at full speed;
//   * structs are value types laid out like C structs; arrays are growable,
//     bounds-checked buffers; misuse (out-of-bounds index, division by zero,
//     failed assert) panics with the source line, like Rust.
// ============================================================================
class LLVMCodeGen {
public:
    LLVMCodeGen(const std::string& moduleName, TypeChecker* tc);
    ~LLVMCodeGen();

    // Main code generation entry point. Returns false on any compile error
    // (already printed to stderr).
    bool generate(const std::vector<std::unique_ptr<Statement>>& statements);

    // Output generation
    bool emitLLVMIR(const std::string& filename);
    bool emitObjectFile(const std::string& filename);
    bool emitExecutable(const std::string& filename);

    // Optimization: 0 = none, 1 = basic, 2 = default, 3 = aggressive
    void optimize(int level = 2);

    // Utility
    void printModule();
    bool verifyModule();

    // Source file: used for diagnostics, debug info and resolving imports.
    void setSourceFile(const std::string& filename);
    void setDebugInfo(bool enable);

    // Extra flags passed to the linker (e.g. -lcurl) and target CPU tuning.
    void addLinkFlag(const std::string& flag);
    // A package dependency: `import "name";` loads `entryFile`.
    void addPackage(const std::string& name, const std::string& entryFile);
    // Editor support: the inferred type of each declaration (line, name, type).
    struct TypeNote { int line; std::string name; std::string type; };
    const std::vector<TypeNote>& typeNotes() const;
    void setNativeCPU(bool enable);
    // Panic on integer overflow and oversized shifts (default at -O0).
    void setOverflowChecks(bool enable);

private:
    std::unique_ptr<CodeGenImpl> impl;
};

#else // !HAVE_LLVM

// Stub implementation when LLVM is not available
class LLVMCodeGen {
public:
    LLVMCodeGen(const std::string&, TypeChecker*) {}

    bool generate(const std::vector<std::unique_ptr<Statement>>&) {
        std::cerr << "Error: YEN was not compiled with LLVM support.\n";
        std::cerr << "Please install LLVM and rebuild to use the compiler.\n";
        std::cerr << "See docs/LLVM_SETUP.md for installation instructions.\n";
        return false;
    }
    bool emitLLVMIR(const std::string&) { return false; }
    bool emitObjectFile(const std::string&) { return false; }
    bool emitExecutable(const std::string&) { return false; }
    void optimize(int = 2) {}
    void printModule() {}
    bool verifyModule() { return false; }
    void setSourceFile(const std::string&) {}
    void setDebugInfo(bool) {}
    void addLinkFlag(const std::string&) {}
    void addPackage(const std::string&, const std::string&) {}
    struct TypeNote { int line; std::string name; std::string type; };
    const std::vector<TypeNote>& typeNotes() const { static std::vector<TypeNote> none; return none; }
    void setNativeCPU(bool) {}
    void setOverflowChecks(bool) {}
};

#endif // HAVE_LLVM

} // namespace yen

#endif // LLVM_CODEGEN_H
