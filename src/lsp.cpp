// YEN language server: `yenc lsp` speaks the Language Server Protocol over
// stdin/stdout. It offers diagnostics (the compiler's own errors, as you
// type), completion (keywords, builtins, and the names declared in the file
// and its imports) and go-to-definition for functions, structs, enums,
// classes and traits.

#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <memory>
#include <regex>
#include <cctype>
#include <algorithm>
#include "yen/lexer.h"
#include "yen/parser.h"
#include "yen/type_checker.h"
#include "yen/llvm_codegen.h"

namespace {

// ---------------------------------------------------------------- JSON
struct Json {
    enum Kind { Null, Bool, Num, Str, Arr, Obj } kind = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> a;
    std::map<std::string, Json> o;

    const Json& operator[](const std::string& k) const {
        static const Json none;
        auto it = o.find(k);
        return it == o.end() ? none : it->second;
    }
    std::string str() const { return kind == Str ? s : ""; }
    long num() const { return kind == Num ? (long)n : 0; }
};

struct JsonReader {
    const std::string& t;
    size_t i = 0;
    explicit JsonReader(const std::string& text) : t(text) {}
    void ws() { while (i < t.size() && isspace((unsigned char)t[i])) i++; }
    Json parse() {
        ws();
        Json v;
        if (i >= t.size()) return v;
        char c = t[i];
        if (c == '{') {
            v.kind = Json::Obj;
            i++;
            ws();
            if (t[i] == '}') { i++; return v; }
            while (i < t.size()) {
                ws();
                std::string k = parse().s;
                ws();
                i++;  // ':'
                v.o[k] = parse();
                ws();
                if (t[i] == ',') { i++; continue; }
                i++;  // '}'
                break;
            }
        } else if (c == '[') {
            v.kind = Json::Arr;
            i++;
            ws();
            if (t[i] == ']') { i++; return v; }
            while (i < t.size()) {
                v.a.push_back(parse());
                ws();
                if (t[i] == ',') { i++; continue; }
                i++;
                break;
            }
        } else if (c == '"') {
            v.kind = Json::Str;
            i++;
            while (i < t.size() && t[i] != '"') {
                if (t[i] == '\\' && i + 1 < t.size()) {
                    char e = t[++i];
                    if (e == 'n') v.s += '\n';
                    else if (e == 't') v.s += '\t';
                    else if (e == 'r') v.s += '\r';
                    else if (e == 'u' && i + 4 < t.size()) {
                        unsigned cp = std::stoul(t.substr(i + 1, 4), nullptr, 16);
                        i += 4;
                        if (cp < 0x80) v.s += (char)cp;
                        else if (cp < 0x800) { v.s += (char)(0xC0 | (cp >> 6)); v.s += (char)(0x80 | (cp & 0x3F)); }
                        else { v.s += (char)(0xE0 | (cp >> 12)); v.s += (char)(0x80 | ((cp >> 6) & 0x3F)); v.s += (char)(0x80 | (cp & 0x3F)); }
                    } else v.s += e;
                    i++;
                } else {
                    v.s += t[i++];
                }
            }
            i++;
        } else if (t.compare(i, 4, "true") == 0) { v.kind = Json::Bool; v.b = true; i += 4; }
        else if (t.compare(i, 5, "false") == 0) { v.kind = Json::Bool; i += 5; }
        else if (t.compare(i, 4, "null") == 0) { i += 4; }
        else {
            v.kind = Json::Num;
            size_t used = 0;
            v.n = std::stod(t.substr(i), &used);
            i += used;
        }
        return v;
    }
};

std::string quote(const std::string& s) {
    std::string r = "\"";
    for (unsigned char c : s) {
        if (c == '"') r += "\\\"";
        else if (c == '\\') r += "\\\\";
        else if (c == '\n') r += "\\n";
        else if (c == '\t') r += "\\t";
        else if (c == '\r') r += "\\r";
        else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); r += b; }
        else r += (char)c;
    }
    return r + "\"";
}

// ---------------------------------------------------------------- transport
bool readMessage(std::string& body) {
    std::string line;
    size_t len = 0;
    while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        if (line.rfind("Content-Length:", 0) == 0) len = std::stoul(line.substr(15));
    }
    if (!std::cin || len == 0) return false;
    body.assign(len, '\0');
    std::cin.read(&body[0], (std::streamsize)len);
    return (size_t)std::cin.gcount() == len;
}

void send(const std::string& json) {
    std::cout << "Content-Length: " << json.size() << "\r\n\r\n" << json;
    std::cout.flush();
}

void respond(const Json& id, const std::string& result) {
    std::string idText = id.kind == Json::Str ? quote(id.s) : std::to_string(id.num());
    send("{\"jsonrpc\":\"2.0\",\"id\":" + idText + ",\"result\":" + result + "}");
}

// ---------------------------------------------------------------- documents
std::string uriToPath(const std::string& uri) {
    std::string p = uri.rfind("file://", 0) == 0 ? uri.substr(7) : uri;
    std::string out;
    for (size_t i = 0; i < p.size(); ++i) {
        if (p[i] == '%' && i + 2 < p.size()) { out += (char)std::stoi(p.substr(i + 1, 2), nullptr, 16); i += 2; }
        else out += p[i];
    }
    return out;
}

struct Decl { std::string name, kind, uri; int line; std::string text; };
std::map<std::string, std::string> docs;  // uri -> text

// Top-level declarations of a text, with their (1-based) lines.
std::vector<Decl> declarations(const std::string& text, const std::string& uri) {
    std::vector<Decl> out;
    static const std::regex re(R"(^\s*(export\s+)?(func|struct|enum|class|trait|data\s+class)\s+([A-Za-z_][A-Za-z0-9_]*))");
    std::istringstream in(text);
    std::string line;
    int n = 0;
    while (std::getline(in, line)) {
        ++n;
        std::smatch m;
        std::string sig = line;
        size_t brace = sig.find('{');
        if (brace != std::string::npos) sig = sig.substr(0, brace);
        while (!sig.empty() && isspace((unsigned char)sig.back())) sig.pop_back();
        while (!sig.empty() && isspace((unsigned char)sig.front())) sig.erase(0, 1);
        if (std::regex_search(line, m, re)) out.push_back({m[3], m[2], uri, n, sig});
        static const std::regex var(R"(^(let|var|const)\s+([A-Za-z_][A-Za-z0-9_]*))");
        if (std::regex_search(line, m, var)) out.push_back({m[2], "variable", uri, n, sig});
    }
    return out;
}

// Runs the parser and the compiler front end on `text`; collects errors.
struct Diag { int line; std::string msg; };
// Inferred types from the last successful check, per document.
std::map<std::string, std::vector<yen::LLVMCodeGen::TypeNote>> typeNotesByUri;

std::vector<Diag> check(const std::string& path, const std::string& text,
                        std::vector<yen::LLVMCodeGen::TypeNote>* notes = nullptr) {
    std::vector<Diag> out;
    std::stringstream captured;
    auto* old = std::cerr.rdbuf(captured.rdbuf());
    try {
        Lexer lexer(text);
        auto tokens = lexer.tokenize();
        Parser parser(tokens);
        auto ast = parser.parse();
        if (!parser.hadError()) {
            yen::TypeChecker tc;
            yen::LLVMCodeGen cg(path, &tc);
            cg.setSourceFile(path);
            cg.generate(ast);
            if (notes) *notes = cg.typeNotes();
        }
    } catch (const std::exception& e) {
        captured << "[line 1] Error: " << e.what() << "\n";
    }
    std::cerr.rdbuf(old);
    static const std::regex parseErr(R"(^\[line (\d+)\] Error(.*)$)");
    static const std::regex compileErr(R"(^.*?:(\d+): error: (.*)$)");
    std::string line;
    while (std::getline(captured, line)) {
        std::smatch m;
        if (std::regex_match(line, m, parseErr)) {
            std::string msg = m[2];
            if (msg.rfind(": ", 0) == 0) msg = msg.substr(2);
            else if (msg.rfind(" at ", 0) == 0) msg = msg.substr(1);
            out.push_back({std::stoi(m[1]), msg});
        } else if (std::regex_match(line, m, compileErr)) {
            out.push_back({std::stoi(m[1]), m[2]});
        } else if (line.find("error:") != std::string::npos) {
            out.push_back({1, line.substr(line.find("error:") + 7)});
        }
    }
    return out;
}

void publishDiagnostics(const std::string& uri) {
    std::vector<yen::LLVMCodeGen::TypeNote> notes;
    auto diags = check(uriToPath(uri), docs[uri], &notes);
    if (!notes.empty()) typeNotesByUri[uri] = notes;
    std::string items;
    for (auto& d : diags) {
        if (!items.empty()) items += ",";
        int l = d.line > 0 ? d.line - 1 : 0;
        items += "{\"range\":{\"start\":{\"line\":" + std::to_string(l) + ",\"character\":0},\"end\":{\"line\":" +
                 std::to_string(l) + ",\"character\":200}},\"severity\":1,\"source\":\"yenc\",\"message\":" +
                 quote(d.msg) + "}";
    }
    send("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":" + quote(uri) +
         ",\"diagnostics\":[" + items + "]}}");
}

std::string wordAt(const std::string& text, long line, long ch) {
    std::istringstream in(text);
    std::string l;
    for (long i = 0; i <= line && std::getline(in, l); ++i) {}
    if (ch > (long)l.size()) ch = (long)l.size();
    auto isWord = [](char c) { return isalnum((unsigned char)c) || c == '_'; };
    long s = ch, e = ch;
    while (s > 0 && isWord(l[s - 1])) s--;
    while (e < (long)l.size() && isWord(l[e])) e++;
    return l.substr(s, e - s);
}

// Occurrences of identifier `word` in `text`: identifier tokens, plus uses
// inside `${...}` of interpolated strings. (line, column) are 0-based.
std::vector<std::pair<int, int>> occurrences(const std::string& text, const std::string& word) {
    std::vector<std::pair<int, int>> out;
    if (word.empty()) return out;
    std::stringstream quiet;
    auto* old = std::cerr.rdbuf(quiet.rdbuf());
    std::vector<Token> tokens;
    try {
        Lexer lexer(text);
        tokens = lexer.tokenize();
    } catch (...) {}
    std::cerr.rdbuf(old);
    for (auto& t : tokens)
        if (t.type == TokenType::Identifier && t.lexeme == word) out.push_back({t.line - 1, t.column - 1});
    auto isWord = [](char c) { return isalnum((unsigned char)c) || c == '_'; };
    std::istringstream in(text);
    std::string line;
    for (int n = 0; std::getline(in, line); ++n) {
        for (size_t at = line.find("${"); at != std::string::npos; at = line.find("${", at + 2)) {
            size_t end = line.find('}', at);
            if (end == std::string::npos) break;
            for (size_t p = line.find(word, at + 2); p != std::string::npos && p < end; p = line.find(word, p + 1)) {
                bool left = p == 0 || !isWord(line[p - 1]);
                bool right = p + word.size() >= line.size() || !isWord(line[p + word.size()]);
                if (left && right) out.push_back({n, (int)p});
            }
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// ---- scopes for rename/references
// A function's extent in the source (0-based positions, inclusive) and the
// names it declares locally (parameters, let/var/const, for and destructuring
// variables, catch/as bindings, lambda parameters).
struct FnScope { std::pair<int, int> from, to; std::set<std::string> locals; };

std::vector<FnScope> functionScopes(const std::string& text) {
    std::stringstream quiet;
    auto* old = std::cerr.rdbuf(quiet.rdbuf());
    std::vector<Token> t;
    try { Lexer lexer(text); t = lexer.tokenize(); } catch (...) {}
    std::cerr.rdbuf(old);
    std::vector<FnScope> out;
    auto pos = [&](size_t i) { return std::make_pair(t[i].line - 1, t[i].column - 1); };
    for (size_t i = 0; i + 1 < t.size(); ++i) {
        if (t[i].type != TokenType::Func || t[i + 1].type != TokenType::Identifier) continue;
        FnScope f;
        f.from = pos(i);
        size_t j = i + 2;
        // parameters: identifiers directly after '(' or ',' at depth 1
        if (j < t.size() && t[j].type == TokenType::Less)  // type parameters
            while (j < t.size() && t[j].type != TokenType::LParen) j++;
        int depth = 0;
        for (; j < t.size(); ++j) {
            if (t[j].type == TokenType::LParen) depth++;
            else if (t[j].type == TokenType::RParen) { if (--depth == 0) break; }
            else if (depth == 1 && t[j].type == TokenType::Identifier &&
                     (t[j - 1].type == TokenType::LParen || t[j - 1].type == TokenType::Comma))
                f.locals.insert(t[j].lexeme);
        }
        // body: from the first '{' to its matching '}'
        while (j < t.size() && t[j].type != TokenType::LBrace) j++;
        int braces = 0;
        size_t k = j;
        for (; k < t.size(); ++k) {
            if (t[k].type == TokenType::LBrace) braces++;
            else if (t[k].type == TokenType::RBrace && --braces == 0) break;
            TokenType ty = t[k].type;
            bool decl = ty == TokenType::Let || ty == TokenType::Var || ty == TokenType::Const ||
                        ty == TokenType::For || ty == TokenType::Catch || ty == TokenType::As;
            if (decl) {  // the following identifiers (also inside ( ... ) / [ ... ])
                size_t m = k + 1;
                if (m < t.size() && (t[m].type == TokenType::LParen || t[m].type == TokenType::LBracket)) {
                    for (++m; m < t.size() && t[m].type != TokenType::RParen && t[m].type != TokenType::RBracket &&
                              t[m].type != TokenType::In; ++m)
                        if (t[m].type == TokenType::Identifier) f.locals.insert(t[m].lexeme);
                } else if (m < t.size() && t[m].type == TokenType::Identifier) {
                    f.locals.insert(t[m].lexeme);
                }
            }
            if (ty == TokenType::Pipe && k + 1 < t.size() && t[k + 1].type == TokenType::Identifier) {
                // lambda parameters |a, b|
                for (size_t m = k + 1; m < t.size() && t[m].type != TokenType::Pipe; ++m)
                    if (t[m].type == TokenType::Identifier) f.locals.insert(t[m].lexeme);
            }
        }
        f.to = k < t.size() ? pos(k) : std::make_pair(1 << 30, 0);
        out.push_back(f);
        i = j;  // nested functions (methods) are found when the outer loop continues inside
    }
    return out;
}

// The innermost function containing a position, or null.
const FnScope* scopeAt(const std::vector<FnScope>& scopes, std::pair<int, int> p) {
    const FnScope* best = nullptr;
    for (auto& f : scopes)
        if (f.from <= p && p <= f.to && (!best || best->from < f.from)) best = &f;
    return best;
}

// Occurrences of the symbol under the cursor, respecting local scopes:
// a local is used only inside its function; a global everywhere except in
// functions that declare a local of the same name.
std::map<std::string, std::vector<std::pair<int, int>>> symbolOccurrences(const std::string& uri, long line, long ch,
                                                                           std::string& word);

std::string rangeJson(int line, int col, size_t len) {
    return "{\"start\":{\"line\":" + std::to_string(line) + ",\"character\":" + std::to_string(col) +
           "},\"end\":{\"line\":" + std::to_string(line) + ",\"character\":" + std::to_string(col + (int)len) + "}}";
}

std::map<std::string, std::vector<std::pair<int, int>>> symbolOccurrences(const std::string& uri, long line, long ch,
                                                                           std::string& word) {
    std::map<std::string, std::vector<std::pair<int, int>>> out;
    word = wordAt(docs[uri], line, ch);
    if (word.empty()) return out;
    auto scopes = functionScopes(docs[uri]);
    const FnScope* here = scopeAt(scopes, {(int)line, (int)ch});
    if (here && here->locals.count(word)) {  // a local: only inside its function
        for (auto& o : occurrences(docs[uri], word))
            if (here->from <= o && o <= here->to) out[uri].push_back(o);
        return out;
    }
    for (auto& [u, text] : docs) {
        auto fs = functionScopes(text);
        for (auto& o : occurrences(text, word)) {
            const FnScope* f = scopeAt(fs, o);
            if (f && f->locals.count(word)) continue;  // shadowed by a local there
            out[u].push_back(o);
        }
    }
    return out;
}

const std::vector<std::string>& keywords() {
    static const std::vector<std::string> k = {
        "let", "var", "const", "func", "return", "if", "else", "while", "for", "in", "loop", "break", "continue",
        "match", "struct", "enum", "class", "trait", "impl", "import", "export", "extern", "defer", "go", "select",
        "try", "catch", "finally", "throw", "true", "false", "None", "Some", "Ok", "Err", "print", "this", "super",
        "int", "float", "bool", "string", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f32", "f64",
        "Option", "Result", "Chan", "Atomic", "Mutex", "dyn", "ptr", "len", "str", "push", "pop", "map", "filter",
        "reduce", "enumerate", "zip", "chan", "send", "recv", "try_recv", "close_chan", "wait_all", "sleep",
        "atomic", "mutex", "json_to_string", "json_parse", "io_read_file", "io_write_file", "io_read_lines",
        "fs_exists", "fs_list_dir", "os_exec", "os_args", "env_get", "path_join", "time_now", "assert", "assert_eq"};
    return k;
}

}  // namespace

int runLanguageServer() {
    std::ios::sync_with_stdio(false);
    std::string body;
    bool shutdown = false;
    while (readMessage(body)) {
        Json msg = JsonReader(body).parse();
        std::string method = msg["method"].str();
        const Json& params = msg["params"];
        if (method == "initialize") {
            respond(msg["id"],
                    "{\"capabilities\":{\"textDocumentSync\":1,\"completionProvider\":{\"triggerCharacters\":[\".\"]},"
                    "\"definitionProvider\":true,\"hoverProvider\":true,"
                    "\"referencesProvider\":true,\"renameProvider\":true},\"serverInfo\":{\"name\":\"yenc\",\"version\":\"0.1.0\"}}");
        } else if (method == "textDocument/didOpen") {
            std::string uri = params["textDocument"]["uri"].str();
            docs[uri] = params["textDocument"]["text"].str();
            publishDiagnostics(uri);
        } else if (method == "textDocument/didChange") {
            std::string uri = params["textDocument"]["uri"].str();
            const Json& changes = params["contentChanges"];
            if (changes.kind == Json::Arr && !changes.a.empty()) docs[uri] = changes.a.back()["text"].str();
            publishDiagnostics(uri);
        } else if (method == "textDocument/didSave") {
            publishDiagnostics(params["textDocument"]["uri"].str());
        } else if (method == "textDocument/didClose") {
            docs.erase(params["textDocument"]["uri"].str());
        } else if (method == "textDocument/completion") {
            std::string uri = params["textDocument"]["uri"].str();
            std::string items;
            std::map<std::string, int> seen;
            auto add = [&](const std::string& label, int kind) {
                if (seen.count(label)) return;
                seen[label] = 1;
                if (!items.empty()) items += ",";
                items += "{\"label\":" + quote(label) + ",\"kind\":" + std::to_string(kind) + "}";
            };
            for (auto& d : declarations(docs[uri], uri))
                add(d.name, d.kind == "func" ? 3 : d.kind == "variable" ? 6 : d.kind == "enum" ? 13 :
                            d.kind == "trait" ? 8 : 22);
            for (auto& k : keywords()) add(k, 14);
            respond(msg["id"], "{\"isIncomplete\":false,\"items\":[" + items + "]}");
        } else if (method == "textDocument/definition") {
            std::string uri = params["textDocument"]["uri"].str();
            std::string word = wordAt(docs[uri], params["position"]["line"].num(), params["position"]["character"].num());
            std::string result = "null";
            std::vector<Decl> all = declarations(docs[uri], uri);
            for (auto& [u, text] : docs)
                if (u != uri) for (auto& d : declarations(text, u)) all.push_back(d);
            for (auto& d : all) {
                if (d.name != word || d.kind == "variable") continue;
                result = "{\"uri\":" + quote(d.uri) + ",\"range\":{\"start\":{\"line\":" + std::to_string(d.line - 1) +
                         ",\"character\":0},\"end\":{\"line\":" + std::to_string(d.line - 1) + ",\"character\":0}}}";
                break;
            }
            respond(msg["id"], result);
        } else if (method == "textDocument/hover") {
            std::string uri = params["textDocument"]["uri"].str();
            long line = params["position"]["line"].num();
            std::string word = wordAt(docs[uri], line, params["position"]["character"].num());
            std::string result = "null";
            // The inferred type: the nearest declaration of the name at or above the cursor.
            std::string inferred;
            int bestLine = -1;
            for (auto& n : typeNotesByUri[uri]) {
                if (n.name != word || n.line - 1 > line || n.line <= bestLine) continue;
                bestLine = n.line;
                inferred = n.type.rfind("func ", 0) == 0 ? n.type : word + ": " + n.type;
            }
            std::string sig;
            std::vector<Decl> all = declarations(docs[uri], uri);
            for (auto& [u, text] : docs)
                if (u != uri) for (auto& d : declarations(text, u)) all.push_back(d);
            for (auto& d : all)
                if (d.name == word && d.kind != "variable") { sig = d.text; break; }
            std::string shown = !inferred.empty() ? inferred : sig;
            if (!shown.empty())
                result = "{\"contents\":{\"kind\":\"markdown\",\"value\":" + quote("```yen\n" + shown + "\n```") + "}}";
            respond(msg["id"], result);
        } else if (method == "textDocument/references" || method == "textDocument/rename") {
            std::string uri = params["textDocument"]["uri"].str();
            std::string word;
            auto occ = symbolOccurrences(uri, params["position"]["line"].num(), params["position"]["character"].num(), word);
            if (word.empty()) { respond(msg["id"], "null"); continue; }
            if (method == "textDocument/references") {
                std::string locs;
                for (auto& [u, list] : occ)
                    for (auto& [l, c] : list) {
                        if (!locs.empty()) locs += ",";
                        locs += "{\"uri\":" + quote(u) + ",\"range\":" + rangeJson(l, c, word.size()) + "}";
                    }
                respond(msg["id"], "[" + locs + "]");
            } else {
                std::string newName = params["newName"].str();
                std::string changes;
                for (auto& [u, list] : occ) {
                    std::string edits;
                    for (auto& [l, c] : list) {
                        if (!edits.empty()) edits += ",";
                        edits += "{\"range\":" + rangeJson(l, c, word.size()) + ",\"newText\":" + quote(newName) + "}";
                    }
                    if (edits.empty()) continue;
                    if (!changes.empty()) changes += ",";
                    changes += quote(u) + ":[" + edits + "]";
                }
                respond(msg["id"], "{\"changes\":{" + changes + "}}");
            }
        } else if (method == "shutdown") {
            shutdown = true;
            respond(msg["id"], "null");
        } else if (method == "exit") {
            return shutdown ? 0 : 1;
        } else if (msg["id"].kind != Json::Null) {
            respond(msg["id"], "null");  // unsupported request
        }
    }
    return 0;
}
