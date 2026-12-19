#include "yen/lexer.h"
#include "yen/parser.h"
#include "yen/native_libs.h"
#include "yen/compiler.h"
#include "yen/stdlib.h"
#include <iostream>
#include <fstream>
#include <sstream>
#include <string>

// Forward declarations
static int runFile(const char* path);
static void runRepl();
static int run(const std::string& source);

Interpreter interpreter;

int main(int argc, char* argv[]) {
    Parser::qualifyModuleNames = false;  // the interpreter keeps one namespace
    initialize_globals(interpreter);
    if (argc >= 2) {
        for (int i = 2; i < argc; ++i) YenNative::scriptArgs().push_back(argv[i]);
        return runFile(argv[1]);
    }
    runRepl();
    return 0;
}

// Exit codes: 65 for syntax errors, 70 for an uncaught runtime error.
static int runFile(const char* path) {
    std::ifstream file(path);
    if (!file) {
        std::cerr << "Error opening file: " << path << std::endl;
        return 66;
    }
    std::stringstream buffer;
    buffer << file.rdbuf();
    return run(buffer.str());
}

static void runRepl() {
    std::string line;
    for (;;) {
        std::cout << "> ";
        if (!std::getline(std::cin, line)) {
            std::cout << std::endl;
            break;
        }
        run(line);
    }
}

static int run(const std::string& source) {
    Lexer lexer(source);
    std::vector<Token> tokens = lexer.tokenize();
    Parser parser(tokens);
    std::vector<std::unique_ptr<Statement>> statements = parser.parse();

    // In case of a syntax error, stop.
    if (parser.hadError()) return 65;

    try {
        try {
            interpreter.execute(statements);
        } catch (const BreakSignal& s) {
            throw std::runtime_error(s.label.empty() ? "`break` outside of a loop"
                                                     : "no enclosing loop is named `" + s.label + "`");
        } catch (const ContinueSignal& s) {
            throw std::runtime_error(s.label.empty() ? "`continue` outside of a loop"
                                                     : "no enclosing loop is named `" + s.label + "`");
        }
    } catch (const std::runtime_error& e) {
        std::cout.flush();
        std::cerr << "Runtime Error: " << e.what() << std::endl;
        return 70;
    }
    return 0;
}

