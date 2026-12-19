#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <memory>
#include <cstdlib>
#include <cstring>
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
    std::vector<std::pair<std::string, std::string>> packages;  // import name -> entry file

    void printHelp() {
        std::cout << "YEN Compiler (yenc) - Compile YEN code to native executables\n\n";
        std::cout << "Usage: yenc <input.yen> [options]\n";
        std::cout << "       yenc new <name> | build [--release] | run [--release] [-- args] | test | check | clean\n";
        std::cout << "       yenc add <name> [path | git+URL[#ref]] | search [text] | deps | update\n";
        std::cout << "       yenc lsp          (language server for editors, over stdin/stdout)\n";
        std::cout << "       yenc fmt [--check] <file.yen>...   (format source files)\n\n";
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

int runProjectCommand(int argc, char* argv[]);
int runLanguageServer();
int runFormatter(int argc, char* argv[]);

// Compiles one program as described by `options`; returns the exit code.
int compile(const CompilerOptions& options);

int main(int argc, char* argv[]) {
    if (argc >= 2) {
        std::string cmd = argv[1];
        if (cmd == "lsp") return runLanguageServer();
        if (cmd == "fmt") return runFormatter(argc, argv);
        if (cmd == "new" || cmd == "build" || cmd == "run" || cmd == "test" || cmd == "check" || cmd == "clean" ||
            cmd == "add" || cmd == "deps" || cmd == "update" || cmd == "search")
            return runProjectCommand(argc, argv);
    }
    CompilerOptions options;

    // Parse command line arguments
    if (!parseArgs(argc, argv, options)) {
        return 1;
    }
    return compile(options);
}

int compile(const CompilerOptions& options) {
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
    for (const auto& [name, file] : options.packages) codegen.addPackage(name, file);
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

// ============================================================================
// PROJECTS: yenc new / build / run / test / check / clean
//
// A project is a directory with a `yen.toml`:
//
//   [package]
//   name = "app"
//   version = "0.1.0"
//   entry = "src/main.yen"        # optional, this is the default
//
//   [build]
//   libs = ["SDL2"]               # -l flags
//   lib_dirs = ["/opt/homebrew/lib"]
//   native = false                # tune for this CPU in release builds
//
// Debug builds (-O0, overflow checks) go to build/debug/<name>, release
// builds (-O3) to build/release/<name>. `yenc test` compiles and runs every
// tests/*.yen: a test passes when it exits with 0 and, if tests/<name>.expected
// exists, prints exactly that.
// ============================================================================
#include <map>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>

namespace {

struct Toml {
    std::map<std::string, std::string> values;          // "section.key" -> scalar
    std::map<std::string, std::vector<std::string>> lists;

    std::string get(const std::string& k, const std::string& def = "") const {
        auto it = values.find(k);
        return it == values.end() ? def : it->second;
    }
    std::vector<std::string> list(const std::string& k) const {
        auto it = lists.find(k);
        return it == lists.end() ? std::vector<std::string>{} : it->second;
    }
};

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

std::string unquote(std::string v) {
    v = trim(v);
    if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) return v.substr(1, v.size() - 2);
    return v;
}

bool parseToml(const std::string& path, Toml& out, std::string& err) {
    std::ifstream in(path);
    if (!in) { err = "cannot read " + path; return false; }
    std::string line, section;
    int n = 0;
    while (std::getline(in, line)) {
        ++n;
        bool inStr = false;
        for (size_t i = 0; i < line.size(); ++i) {  // strip comments outside strings
            if (line[i] == '"') inStr = !inStr;
            if (line[i] == '#' && !inStr) { line = line.substr(0, i); break; }
        }
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == '[') {
            if (line.back() != ']') { err = path + ":" + std::to_string(n) + ": bad section"; return false; }
            section = trim(line.substr(1, line.size() - 2));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) { err = path + ":" + std::to_string(n) + ": expected key = value"; return false; }
        std::string key = (section.empty() ? "" : section + ".") + trim(line.substr(0, eq));
        std::string val = trim(line.substr(eq + 1));
        if (!val.empty() && val.front() == '[') {
            std::vector<std::string> items;
            std::string body = val.substr(1, val.rfind(']') == std::string::npos ? std::string::npos : val.rfind(']') - 1);
            std::stringstream ss(body);
            std::string item;
            while (std::getline(ss, item, ',')) if (!trim(item).empty()) items.push_back(unquote(item));
            out.lists[key] = items;
        } else {
            out.values[key] = unquote(val);
        }
    }
    return true;
}

bool fileExists(const std::string& p) { struct stat st; return stat(p.c_str(), &st) == 0; }

void makeDirs(const std::string& path) {
    std::string cur;
    std::stringstream ss(path);
    std::string part;
    if (!path.empty() && path[0] == '/') cur = "/";
    while (std::getline(ss, part, '/')) {
        if (part.empty()) continue;
        cur += part + "/";
        mkdir(cur.c_str(), 0755);
    }
}

bool writeFile(const std::string& path, const std::string& text) {
    std::ofstream out(path);
    if (!out) return false;
    out << text;
    return true;
}

// Finds yen.toml in the current directory or a parent; chdirs to the project root.
bool findProject(Toml& toml) {
    char buf[4096];
    if (!getcwd(buf, sizeof buf)) return false;
    std::string dir = buf;
    while (true) {
        if (fileExists(dir + "/yen.toml")) {
            if (chdir(dir.c_str()) != 0) return false;
            std::string err;
            if (!parseToml("yen.toml", toml, err)) { std::cerr << "yenc: " << err << "\n"; return false; }
            return true;
        }
        size_t slash = dir.find_last_of('/');
        if (slash == std::string::npos || dir == "/") break;
        dir = slash == 0 ? "/" : dir.substr(0, slash);
        if (dir == "/" && !fileExists("/yen.toml")) break;
    }
    std::cerr << "yenc: no yen.toml found in this directory or its parents (create a project with `yenc new <name>`)\n";
    return false;
}

// ---- dependencies
// [dependencies]
// mathx = "../mathx"                               # a local project or directory
// utils = "git+https://github.com/me/utils.git#v1.0" # git, optional tag/branch
// `import "mathx";` loads the package's library file: its yen.toml
// `[package] lib` (default src/lib.yen, then lib.yen, then <name>.yen).
// Git packages are cloned once into ~/.yen/packages/<name>-<ref>.
std::string absPath(const std::string& p) {
    char buf[4096];
    return realpath(p.c_str(), buf) ? std::string(buf) : p;
}

std::string packageCache() {
    const char* home = std::getenv("YEN_HOME");
    std::string dir = home && *home ? home : std::string(std::getenv("HOME") ? std::getenv("HOME") : ".") + "/.yen";
    return dir + "/packages";
}

// ---- semantic versions: `#^1.2`, `#~1.2.3`, `#>=1.0`, `#1.4.0`, `#*`
struct SemVer { int major = 0, minor = 0, patch = 0; bool ok = false; };

SemVer parseVersion(std::string v) {
    SemVer r;
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v = v.substr(1);
    int parts[3] = {0, 0, 0}, n = 0;
    size_t i = 0;
    while (n < 3 && i < v.size() && isdigit((unsigned char)v[i])) {
        int x = 0;
        while (i < v.size() && isdigit((unsigned char)v[i])) x = x * 10 + (v[i++] - '0');
        parts[n++] = x;
        if (i < v.size() && v[i] == '.') i++; else break;
    }
    if (n == 0 || i != v.size()) return r;  // pre-release tags are not candidates
    r.major = parts[0]; r.minor = parts[1]; r.patch = parts[2]; r.ok = true;
    return r;
}

bool lessVersion(const SemVer& a, const SemVer& b) {
    if (a.major != b.major) return a.major < b.major;
    if (a.minor != b.minor) return a.minor < b.minor;
    return a.patch < b.patch;
}

bool isVersionRange(const std::string& ref) {
    if (ref.empty()) return false;
    char c = ref[0];
    return c == '^' || c == '~' || c == '>' || c == '=' || c == '*' || isdigit((unsigned char)c);
}

bool satisfies(const SemVer& v, const std::string& range) {
    if (range == "*") return true;
    std::string op, rest = range;
    for (const char* o : {">=", "<=", "^", "~", ">", "<", "="})
        if (rest.rfind(o, 0) == 0) { op = o; rest = rest.substr(strlen(o)); break; }
    SemVer r = parseVersion(rest);
    if (!r.ok) return false;
    int dots = (int)std::count(rest.begin(), rest.end(), '.');
    if (op == "^") {  // same major (or same minor for 0.x), not older
        if (lessVersion(v, r)) return false;
        return r.major > 0 ? v.major == r.major : v.major == 0 && v.minor == r.minor;
    }
    if (op == "~") return !lessVersion(v, r) && v.major == r.major && v.minor == r.minor;
    if (op == ">=") return !lessVersion(v, r);
    if (op == ">") return lessVersion(r, v);
    if (op == "<=") return !lessVersion(r, v);
    if (op == "<") return lessVersion(v, r);
    // exact, or a prefix like `1.4` (any 1.4.x)
    if (v.major != r.major) return false;
    if (dots >= 1 && v.minor != r.minor) return false;
    if (dots >= 2 && v.patch != r.patch) return false;
    return true;
}

// The newest tag of `url` that satisfies `range` ("" if none).
std::string resolveVersion(const std::string& url, const std::string& range) {
    std::string out;
    FILE* p = popen(("git ls-remote --tags --refs '" + url + "' 2>/dev/null").c_str(), "r");
    if (!p) return "";
    char buf[1024];
    std::string best;
    SemVer bestV;
    while (fgets(buf, sizeof buf, p)) {
        std::string line = trim(buf);
        size_t at = line.find("refs/tags/");
        if (at == std::string::npos) continue;
        std::string tag = line.substr(at + 10);
        SemVer v = parseVersion(tag);
        if (!v.ok || !satisfies(v, range)) continue;
        if (best.empty() || lessVersion(bestV, v)) { best = tag; bestV = v; }
    }
    pclose(p);
    return best;
}

// yen.lock: the tag chosen for each version range (`name = "spec|tag"`).
std::map<std::string, std::string> lockEntries;
bool lockChanged = false;

void loadLock() {
    lockEntries.clear();
    Toml lock;
    std::string err;
    if (fileExists("yen.lock") && parseToml("yen.lock", lock, err))
        for (auto& [k, v] : lock.values) lockEntries[k] = v;
}

void saveLock() {
    if (!lockChanged) return;
    std::string text = "# Generated by yenc: the version chosen for each dependency range.\n"
                       "# Commit it for reproducible builds; `yenc update` re-resolves.\n";
    for (auto& [k, v] : lockEntries) text += k + " = \"" + v + "\"\n";
    writeFile("yen.lock", text);
    lockChanged = false;
}

bool fetchGit(const std::string& name, const std::string& spec, std::string& dir, bool refresh) {
    std::string url = spec.substr(4), ref;
    size_t hash = url.find('#');
    if (hash != std::string::npos) { ref = url.substr(hash + 1); url = url.substr(0, hash); }
    if (isVersionRange(ref)) {
        std::string range = ref;
        auto locked = lockEntries.find(name);
        std::string prefix = spec + "|";
        if (!refresh && locked != lockEntries.end() && locked->second.rfind(prefix, 0) == 0) {
            ref = locked->second.substr(prefix.size());
        } else {
            ref = resolveVersion(url, range);
            if (ref.empty()) {
                std::cerr << "yenc: no tag of " << url << " matches `" << range << "` (package `" << name << "`)\n";
                return false;
            }
            std::cerr << "   Resolving " << name << " " << range << " -> " << ref << "\n";
            lockEntries[name] = spec + "|" + ref;
            lockChanged = true;
        }
    }
    dir = packageCache() + "/" + name + "-" + (ref.empty() ? "HEAD" : ref);
    if (refresh && fileExists(dir)) std::system(("rm -rf '" + dir + "'").c_str());
    if (fileExists(dir)) return true;
    makeDirs(packageCache());
    std::cerr << "    Fetching " << name << " (" << url << (ref.empty() ? "" : " @ " + ref) << ")\n";
    std::string cmd = "git -c advice.detachedHead=false clone --quiet --depth 1 " + (ref.empty() ? std::string() : "--branch '" + ref + "' ") + "'" +
                      url + "' '" + dir + "' 2>&1";
    if (std::system(cmd.c_str()) != 0) {
        std::cerr << "yenc: could not fetch package `" << name << "` from " << url << "\n";
        return false;
    }
    return true;
}

std::string packageEntry(const std::string& name, const std::string& dir, Toml& depToml, bool& hasToml) {
    hasToml = fileExists(dir + "/yen.toml");
    if (hasToml) {
        std::string err;
        if (!parseToml(dir + "/yen.toml", depToml, err)) { std::cerr << "yenc: " << err << "\n"; return ""; }
        std::string lib = depToml.get("package.lib");
        if (!lib.empty()) return dir + "/" + lib;
    }
    for (const auto& c : {std::string("src/lib.yen"), std::string("lib.yen"), name + ".yen"})
        if (fileExists(dir + "/" + c)) return dir + "/" + c;
    return "";
}

// Resolves the dependencies of the project in `dir` (recursively).
bool resolveDeps(const std::string& dir, const Toml& toml, std::map<std::string, std::string>& out,
                 std::map<std::string, std::string>& dirs, bool refresh) {
    for (const auto& [key, spec] : toml.values) {
        if (key.rfind("dependencies.", 0) != 0) continue;
        std::string name = key.substr(13);
        std::string pdir;
        if (spec.rfind("git+", 0) == 0) {
            if (!fetchGit(name, spec, pdir, refresh)) return false;
        } else {
            pdir = spec.empty() || spec[0] == '/' ? spec : dir + "/" + spec;
            if (!fileExists(pdir)) { std::cerr << "yenc: dependency `" << name << "`: no directory " << pdir << "\n"; return false; }
        }
        pdir = absPath(pdir);
        if (dirs.count(name)) {
            if (dirs[name] != pdir) {
                std::cerr << "yenc: dependency `" << name << "` is required from two places:\n  " << dirs[name]
                          << "\n  " << pdir << "\n";
                return false;
            }
            continue;
        }
        Toml depToml;
        bool hasToml = false;
        std::string entry = packageEntry(name, pdir, depToml, hasToml);
        if (entry.empty()) {
            std::cerr << "yenc: dependency `" << name << "` in " << pdir
                      << " has no library file (set `lib` in its yen.toml, or add src/lib.yen)\n";
            return false;
        }
        dirs[name] = pdir;
        out[name] = absPath(entry);
        if (hasToml && !resolveDeps(pdir, depToml, out, dirs, refresh)) return false;
    }
    return true;
}

bool projectPackages(const Toml& toml, std::vector<std::pair<std::string, std::string>>& out, bool refresh = false) {
    std::map<std::string, std::string> pk, dirs;
    char buf[4096];
    std::string root = getcwd(buf, sizeof buf) ? buf : ".";
    loadLock();
    if (!resolveDeps(root, toml, pk, dirs, refresh)) return false;
    saveLock();
    out.assign(pk.begin(), pk.end());
    return true;
}

CompilerOptions projectOptions(const Toml& toml, bool release) {
    CompilerOptions o;
    o.inputFile = toml.get("package.entry", "src/main.yen");
    std::string name = toml.get("package.name", "app");
    std::string dir = std::string("build/") + (release ? "release" : "debug");
    makeDirs(dir);
    o.outputFile = dir + "/" + name;
    o.optimizationLevel = release ? 3 : 0;
    o.nativeCPU = release && toml.get("build.native") == "true";
    for (auto& d : toml.list("build.lib_dirs")) o.linkFlags.push_back("-L" + d);
    for (auto& l : toml.list("build.libs")) o.linkFlags.push_back("-l" + l);
    if (!projectPackages(toml, o.packages)) o.inputFile.clear();  // reported; compile() will stop
    return o;
}

// ---- registry: names -> git URLs, from an index file
// The index is a TOML file with a [packages] table (`json = "git+https://..."`).
// It comes from $YEN_REGISTRY or `[registry] index` in yen.toml: a local
// path, or `git+URL` (cloned into the package cache and refreshed on use).
bool loadRegistry(const Toml& project, Toml& index) {
    const char* env = std::getenv("YEN_REGISTRY");
    std::string where = env && *env ? env : project.get("registry.index");
    if (where.empty()) {
        std::cerr << "yenc: no package registry configured; set `[registry] index = \"...\"` in yen.toml or "
                     "YEN_REGISTRY (a local index.toml or git+URL of a repository with index.toml)\n";
        return false;
    }
    std::string file = where;
    if (where.rfind("git+", 0) == 0) {
        std::string dir = packageCache() + "/registry";
        makeDirs(packageCache());
        std::string url = where.substr(4);
        std::string cmd = fileExists(dir) ? "git -C '" + dir + "' pull --quiet 2>&1"
                                          : "git clone --quiet --depth 1 '" + url + "' '" + dir + "' 2>&1";
        if (std::system(cmd.c_str()) != 0) { std::cerr << "yenc: cannot fetch the registry " << url << "\n"; return false; }
        file = dir + "/index.toml";
    }
    std::string err;
    if (!parseToml(file, index, err)) { std::cerr << "yenc: registry: " << err << "\n"; return false; }
    return true;
}

// `git+URL` -> `git+URL#^MAJOR.MINOR` of its newest version tag (or unchanged).
std::string latestSpec(const std::string& gitSpec) {
    std::string latest = resolveVersion(gitSpec.substr(4), "*");
    SemVer v = parseVersion(latest);
    if (!v.ok) return gitSpec;
    return gitSpec + "#^" + std::to_string(v.major) + "." + std::to_string(v.minor);
}

int cmdSearch(const Toml& project, const std::string& query) {
    Toml index;
    if (!loadRegistry(project, index)) return 1;
    int n = 0;
    for (auto& [k, v] : index.values) {
        if (k.rfind("packages.", 0) != 0) continue;
        std::string name = k.substr(9);
        if (query.empty() || name.find(query) != std::string::npos) { std::cout << name << "  " << v << "\n"; n++; }
    }
    if (!n) std::cout << "no packages match `" << query << "`\n";
    return 0;
}

int cmdAdd(int argc, char* argv[]) {
    if (argc < 3) {
        std::cerr << "usage: yenc add <name> [path | git+URL[#ref]]   (without a source: from the registry)\n";
        return 1;
    }
    std::string name = argv[2], spec = argc > 3 ? argv[3] : "";
    if (spec.empty()) {
        Toml project, index;
        std::string err;
        parseToml("yen.toml", project, err);
        if (!loadRegistry(project, index)) return 1;
        std::string url = index.get("packages." + name);
        if (url.empty()) { std::cerr << "yenc: package `" << name << "` is not in the registry (try `yenc search`)\n"; return 1; }
        spec = url.rfind("git+", 0) == 0 && url.find('#') == std::string::npos ? latestSpec(url) : url;
    }
    std::ifstream in("yen.toml");
    std::stringstream ss;
    ss << in.rdbuf();
    std::string text = ss.str();
    std::string line = name + " = \"" + spec + "\"\n";
    size_t sec = text.find("[dependencies]");
    if (sec == std::string::npos) {
        if (!text.empty() && text.back() != '\n') text += "\n";
        text += "\n[dependencies]\n" + line;
    } else {
        size_t eol = text.find('\n', sec);
        text.insert(eol == std::string::npos ? text.size() : eol + 1, line);
    }
    if (!writeFile("yen.toml", text)) { std::cerr << "yenc: cannot write yen.toml\n"; return 1; }
    Toml toml;
    std::string err;
    std::vector<std::pair<std::string, std::string>> pk;
    if (!parseToml("yen.toml", toml, err) || !projectPackages(toml, pk)) return 1;
    std::cout << "added `" << name << "` (" << spec << "); use it with `import \"" << name << "\";`\n";
    return 0;
}

int cmdNew(const std::string& name) {
    if (name.empty()) { std::cerr << "usage: yenc new <name>\n"; return 1; }
    if (fileExists(name)) { std::cerr << "yenc: `" << name << "` already exists\n"; return 1; }
    makeDirs(name + "/src");
    makeDirs(name + "/tests");
    writeFile(name + "/yen.toml",
              "[package]\nname = \"" + name + "\"\nversion = \"0.1.0\"\nentry = \"src/main.yen\"\nlib = \"src/lib.yen\"\n\n"
              "[dependencies]\n# mathx = \"../mathx\"\n# utils = \"git+https://github.com/me/utils.git#v1.0\"\n\n"
              "[build]\n# libs = [\"SDL2\"]\n# lib_dirs = [\"/opt/homebrew/lib\"]\nnative = false\n");
    writeFile(name + "/src/main.yen",
              "import \"lib.yen\";\n\nprint greet(\"" + name + "\");\n");
    writeFile(name + "/src/lib.yen",
              "func greet(who: string) -> string {\n    return \"Hello from \" + who + \"!\";\n}\n");
    writeFile(name + "/tests/greet_test.yen",
              "import \"../src/lib.yen\";\n\nassert_eq(greet(\"yen\"), \"Hello from yen!\");\nprint \"ok\";\n");
    writeFile(name + "/tests/greet_test.expected", "ok\n");
    writeFile(name + "/.gitignore", "build/\n");
    std::cout << "Created project `" << name << "`:\n"
              << "  " << name << "/yen.toml\n  " << name << "/src/main.yen\n  " << name << "/src/lib.yen\n  "
              << name << "/tests/greet_test.yen\n\nNext: cd " << name << " && yenc run\n";
    return 0;
}

std::string runCapture(const std::string& cmd, int& status) {
    std::string out;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) { status = -1; return out; }
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, p)) > 0) out.append(buf, n);
    int rc = pclose(p);
    status = WIFEXITED(rc) ? WEXITSTATUS(rc) : 1;
    return out;
}

int cmdTest(const Toml& toml) {
    std::vector<std::string> tests;
    if (DIR* d = opendir("tests")) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n.size() > 4 && n.substr(n.size() - 4) == ".yen") tests.push_back(n);
        }
        closedir(d);
    }
    std::sort(tests.begin(), tests.end());
    if (tests.empty()) { std::cout << "no tests found in tests/\n"; return 0; }
    makeDirs("build/test");
    int passed = 0;
    std::cout << "running " << tests.size() << " test(s)\n";
    for (auto& t : tests) {
        std::string base = t.substr(0, t.size() - 4);
        CompilerOptions o = projectOptions(toml, false);
        if (o.inputFile.empty()) return 1;
        o.inputFile = "tests/" + t;
        o.outputFile = "build/test/" + base;
        std::cout.flush();
        bool ok = compile(o) == 0;
        std::string why;
        if (ok) {
            int status = 0;
            std::string out = runCapture("'./" + o.outputFile + "' 2>&1", status);
            std::string expectedPath = "tests/" + base + ".expected";
            if (status != 0) { ok = false; why = "exit code " + std::to_string(status) + "\n" + out; }
            else if (fileExists(expectedPath)) {
                std::ifstream in(expectedPath);
                std::stringstream ss;
                ss << in.rdbuf();
                if (ss.str() != out) { ok = false; why = "output differs\n--- expected\n" + ss.str() + "--- got\n" + out; }
            }
        } else {
            why = "does not compile";
        }
        std::cout << (ok ? "  ok    " : "  FAIL  ") << base << "\n";
        if (!ok) std::cout << "        " << why << "\n";
        passed += ok;
    }
    std::cout << "\ntest result: " << (passed == (int)tests.size() ? "ok" : "FAILED") << ". " << passed << " passed; "
              << tests.size() - passed << " failed\n";
    return passed == (int)tests.size() ? 0 : 1;
}

}  // namespace

int runProjectCommand(int argc, char* argv[]) {
    std::string cmd = argv[1];
    if (cmd == "new") return cmdNew(argc > 2 ? argv[2] : "");
    Toml toml;
    if (!findProject(toml)) return 1;
    bool release = false;
    std::vector<std::string> runArgs;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--release" || a == "-r") release = true;
        else if (a == "--") { for (++i; i < argc; ++i) runArgs.push_back(argv[i]); }
        else runArgs.push_back(a);
    }
    if (cmd == "clean") {
        int rc = std::system("rm -rf build");
        std::cout << "removed build/\n";
        return rc == 0 ? 0 : 1;
    }
    if (cmd == "test") return cmdTest(toml);
    if (cmd == "add") return cmdAdd(argc, argv);
    if (cmd == "search") return cmdSearch(toml, argc > 2 ? argv[2] : "");
    if (cmd == "deps" || cmd == "update") {
        std::vector<std::pair<std::string, std::string>> pk;
        if (!projectPackages(toml, pk, cmd == "update")) return 1;
        if (pk.empty()) std::cout << "no dependencies\n";
        for (auto& [n, f] : pk) std::cout << n << " -> " << f << "\n";
        return 0;
    }
    CompilerOptions o = projectOptions(toml, release);
    if (o.inputFile.empty()) return 1;
    if (cmd == "check") {
        o.typeCheckOnly = true;
        return compile(o);
    }
    std::string name = toml.get("package.name", "app");
    std::cerr << "   Compiling " << name << " v" << toml.get("package.version", "0.1.0") << " ("
              << (release ? "release, -O3" : "debug, -O0 + overflow checks") << ")\n";
    if (cmd == "run") {
        o.run = true;
        o.runArgs = runArgs;
    }
    int rc = compile(o);
    if (rc == 0 && cmd == "build") std::cerr << "    Finished " << o.outputFile << "\n";
    return rc;
}
