#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <memory>
#include <cstdlib>
#include <sys/wait.h>
#include "yen/lexer.h"
#include "yen/parser.h"
#include "yen/type_checker.h"
#include "yen/llvm_codegen.h"

// Command line options
struct CompilerOptions {
    std::string inputFile;
    std::string outputFile;
    bool emitLLVM = false;
    bool emitObject = false;
    bool compileOnly = false;
    int optimizationLevel = 2;
    bool verbose = false;
    bool typeCheckOnly = false;
    bool debugInfo = false;
    bool nativeCPU = false;
    bool run = false;
    int overflowChecks = -1;  // -1: default (on at -O0)
    std::vector<std::string> linkFlags;
    std::vector<std::string> runArgs;

    void printHelp() {
        std::cout << "YEN Compiler (yenc) - Compile YEN code to native executables\n\n";
        std::cout << "Usage: yenc <input.yen> [options]\n\n";
        std::cout << "Options:\n";
        std::cout << "  -o <file>        Output file name (default: a.out)\n";
        std::cout << "  -c               Compile to object file only (.o)\n";
        std::cout << "  -g, --debug      Emit debug info (DWARF) for lldb/gdb\n";
        std::cout << "  --emit-llvm      Emit LLVM IR (.ll file)\n";
        std::cout << "  -O0 .. -O3       Optimization level (default: -O2)\n";
        std::cout << "  --opt=<level>    Same as -O<level>\n";
        std::cout << "  --native         Tune for this machine's CPU (like -march=native)\n";
        std::cout << "  --overflow-checks / --no-overflow-checks\n";
        std::cout << "                   Panic on integer overflow (default: on at -O0, off otherwise)\n";
        std::cout << "  -l<lib>, -L<dir> Extra libraries / library paths for the linker\n";
        std::cout << "  --run [args...]  Compile, then run the program with the given arguments\n";
        std::cout << "  --type-check     Only check the program (types, mutability), don't emit code\n";
        std::cout << "  -v, --verbose    Verbose output\n";
        std::cout << "  -h, --help       Show this help message\n\n";
        std::cout << "Examples:\n";
        std::cout << "  yenc script.yen -o myprogram\n";
        std::cout << "  yenc script.yen -O3 --native -o fast\n";
        std::cout << "  yenc script.yen --run\n";
        std::cout << "  yenc script.yen --emit-llvm\n";
        std::cout << "  yenc script.yen -c -o script.o\n";
        std::cout << "  yenc script.yen --type-check\n";
    }
};

bool parseArgs(int argc, char* argv[], CompilerOptions& options) {
    if (argc < 2) {
        std::cerr << "Error: No input file specified\n";
        options.printHelp();
        return false;
    }

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];

        if (arg == "-h" || arg == "--help") {
            options.printHelp();
            return false;
        } else if (arg == "-v" || arg == "--verbose") {
            options.verbose = true;
        } else if (arg == "-g" || arg == "--debug") {
            options.debugInfo = true;
        } else if (arg == "--overflow-checks") {
            options.overflowChecks = 1;
        } else if (arg == "--no-overflow-checks") {
            options.overflowChecks = 0;
        } else if (arg == "--native") {
            options.nativeCPU = true;
        } else if (arg == "--run") {
            options.run = true;
            for (++i; i < argc; ++i) options.runArgs.push_back(argv[i]);
            break;
        } else if ((arg.rfind("-l", 0) == 0 || arg.rfind("-L", 0) == 0) && arg.size() > 2) {
            options.linkFlags.push_back(arg);
        } else if (arg.size() == 3 && arg[0] == '-' && arg[1] == 'O' && arg[2] >= '0' && arg[2] <= '3') {
            options.optimizationLevel = arg[2] - '0';
        } else if (arg == "-o" && i + 1 < argc) {
            options.outputFile = argv[++i];
        } else if (arg == "-c") {
            options.compileOnly = true;
        } else if (arg == "--emit-llvm") {
            options.emitLLVM = true;
        } else if (arg == "--type-check") {
            options.typeCheckOnly = true;
        } else if (arg.find("--opt=") == 0) {
            try {
                options.optimizationLevel = std::stoi(arg.substr(6));
                if (options.optimizationLevel < 0 || options.optimizationLevel > 3) {
                    std::cerr << "Error: Optimization level must be 0-3\n";
                    return false;
                }
            } catch (...) {
                std::cerr << "Error: Invalid optimization level\n";
                return false;
            }
        } else if (arg[0] != '-') {
            options.inputFile = arg;
        } else {
            std::cerr << "Error: Unknown option: " << arg << "\n";
            options.printHelp();
            return false;
        }
    }

    if (options.inputFile.empty()) {
        std::cerr << "Error: No input file specified\n";
        options.printHelp();
        return false;
    }

    // Set default output file if not specified
    if (options.outputFile.empty()) {
        if (options.run) {
            std::string base = options.inputFile;
            size_t slash = base.find_last_of('/');
            if (slash != std::string::npos) base = base.substr(slash + 1);
            size_t dot = base.rfind('.');
            if (dot != std::string::npos) base = base.substr(0, dot);
            const char* tmp = std::getenv("TMPDIR");
            std::string dir = tmp && *tmp ? tmp : "/tmp";
            if (dir.back() != '/') dir += '/';
            options.outputFile = dir + "yenc-run-" + base;
        } else if (options.emitLLVM) {
            options.outputFile = "output.ll";
        } else if (options.compileOnly) {
            options.outputFile = "output.o";
        } else {
            options.outputFile = "a.out";
        }
    }

    return true;
}

std::string readFile(const std::string& filename) {
    std::ifstream file(filename);
    if (!file) {
        std::cerr << "Error: Could not open file: " << filename << "\n";
        return "";
    }

    std::stringstream buffer;
    buffer << file.rdbuf();
    return buffer.str();
}

int main(int argc, char* argv[]) {
    CompilerOptions options;

    // Parse command line arguments
    if (!parseArgs(argc, argv, options)) {
        return 1;
    }

    if (options.verbose) {
        std::cout << "YEN Compiler v0.1.0\n";
        std::cout << "Input file: " << options.inputFile << "\n";
        std::cout << "Output file: " << options.outputFile << "\n";
        std::cout << "Optimization level: " << options.optimizationLevel << "\n";
    }

    // Read source file
    std::string source = readFile(options.inputFile);
    if (source.empty()) {
        return 1;
    }

    // ========================================================================
    // LEXING
    // ========================================================================
    if (options.verbose) {
        std::cout << "\n[1/4] Lexing...\n";
    }

    Lexer lexer(source);
    std::vector<Token> tokens = lexer.tokenize();

    if (options.verbose) {
        std::cout << "Generated " << tokens.size() << " tokens\n";
    }

    // ========================================================================
    // PARSING
    // ========================================================================
    if (options.verbose) {
        std::cout << "\n[2/4] Parsing...\n";
    }

    Parser parser(tokens);
    std::vector<std::unique_ptr<Statement>> ast;

    try {
        ast = parser.parse();
    } catch (const std::exception& e) {
        std::cerr << "Parse error: " << e.what() << "\n";
        return 1;
    }
    if (parser.hadError()) {
        std::cerr << "yenc: aborting due to parse errors\n";
        return 1;
    }

    if (options.verbose) {
        std::cout << "Generated AST with " << ast.size() << " top-level statements\n";
    }

    // ========================================================================
    // CHECKING + CODE GENERATION
    // The code generator is the type checker: it infers and checks every
    // expression while lowering it, and reports errors with line numbers.
    // ========================================================================
    if (options.verbose) {
        std::cout << "\n[3/4] Checking and generating code...\n";
    }

    yen::TypeChecker typeChecker;
    yen::LLVMCodeGen codegen(options.inputFile, &typeChecker);
    codegen.setSourceFile(options.inputFile);
    if (options.nativeCPU) codegen.setNativeCPU(true);
    codegen.setOverflowChecks(options.overflowChecks == 1 ||
                              (options.overflowChecks == -1 && options.optimizationLevel == 0));
    for (const auto& f : options.linkFlags) codegen.addLinkFlag(f);
    codegen.setDebugInfo(options.debugInfo);

    if (!codegen.generate(ast)) {
        return 1;
    }

    if (options.typeCheckOnly) {
        std::cout << "Type checking successful!\n";
        return 0;
    }

    if (options.optimizationLevel > 0) {
        if (options.verbose) {
            std::cout << "Optimizing (level " << options.optimizationLevel << ")...\n";
        }
        codegen.optimize(options.optimizationLevel);
    }

    if (!codegen.verifyModule()) {
        return 1;
    }

    // ========================================================================
    // OUTPUT
    // ========================================================================
    if (options.verbose) {
        std::cout << "\n[4/4] Writing " << options.outputFile << "...\n";
    }
    bool ok;
    if (options.emitLLVM) {
        ok = codegen.emitLLVMIR(options.outputFile);
    } else if (options.compileOnly) {
        ok = codegen.emitObjectFile(options.outputFile);
    } else {
        ok = codegen.emitExecutable(options.outputFile);
    }
    if (!ok) {
        return 1;
    }

    if (options.verbose) {
        std::cout << "\nCompilation successful!\n";
        std::cout << "Output written to: " << options.outputFile << "\n";
    }

    if (options.run && !options.emitLLVM && !options.compileOnly) {
        std::string cmd = options.outputFile;
        if (cmd.find('/') == std::string::npos) cmd = "./" + cmd;
        cmd = "'" + cmd + "'";
        for (const auto& a : options.runArgs) cmd += " '" + a + "'";
        int rc = std::system(cmd.c_str());
        if (rc == -1) return 1;
        return WIFEXITED(rc) ? WEXITSTATUS(rc) : 1;
    }

    return 0;
}
