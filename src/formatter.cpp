// `yenc fmt`: a conservative formatter for YEN source.
//
// It re-indents every line from the nesting of (), [] and {} (4 spaces per
// level), trims trailing whitespace, collapses runs of blank lines to one,
// drops blank lines right after `{` and before `}`, and ends the file with a
// single newline. Strings (including ${...} interpolations) and comments are
// never changed, and continuation lines inside parentheses or brackets keep
// one extra level.

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct LineInfo {
    std::string text;   // trimmed content
    int depthBefore;    // nesting at the start of the line
    int closesFirst;    // closing brackets at the very start of the line
    bool verbatim;      // starts inside a string or block comment: kept as is
};

std::string trimRight(const std::string& s) {
    size_t e = s.find_last_not_of(" \t\r");
    return e == std::string::npos ? "" : s.substr(0, e + 1);
}

std::string trimLeft(const std::string& s) {
    size_t b = s.find_first_not_of(" \t");
    return b == std::string::npos ? "" : s.substr(b);
}

}  // namespace

std::string formatYen(const std::string& src) {
    std::vector<std::string> raw;
    {
        std::stringstream ss(src);
        std::string l;
        while (std::getline(ss, l)) raw.push_back(l);
    }
    // Scan the whole text once to know, for each line, the nesting depth at
    // its start, skipping brackets inside strings and comments.
    std::vector<LineInfo> lines;
    int depth = 0;
    bool inBlockComment = false;
    char inString = 0;        // quote char while inside a string spanning lines
    for (auto& r : raw) {
        LineInfo li;
        bool lineStartsInString = inString != 0;
        li.verbatim = lineStartsInString || inBlockComment;
        li.text = li.verbatim ? trimRight(r) : trimLeft(trimRight(r));
        li.depthBefore = depth;
        li.closesFirst = 0;
        bool leading = !lineStartsInString && !inBlockComment;
        int interp = 0;  // ${ ... } nesting inside a string
        for (size_t i = 0; i < li.text.size(); ++i) {
            char c = li.text[i];
            char n = i + 1 < li.text.size() ? li.text[i + 1] : 0;
            if (inBlockComment) {
                if (c == '*' && n == '/') { inBlockComment = false; ++i; }
                continue;
            }
            if (inString) {
                if (c == '\\') { ++i; continue; }
                if (c == '$' && n == '{') { interp++; ++i; continue; }
                if (interp > 0) {
                    if (c == '{') interp++;
                    else if (c == '}') interp--;
                    continue;
                }
                if (c == inString) inString = 0;
                continue;
            }
            if (c == '/' && n == '/') break;
            if (c == '/' && n == '*') { inBlockComment = true; ++i; continue; }
            if (c == '"' || c == '\'') { inString = c; leading = false; continue; }
            if (c == '{' || c == '(' || c == '[') { depth++; leading = false; continue; }
            if (c == '}' || c == ')' || c == ']') {
                depth = depth > 0 ? depth - 1 : 0;
                if (leading) li.closesFirst++;
                continue;
            }
            if (c != ' ' && c != '\t') leading = false;
        }
        // An unterminated quote at the end of a line: YEN strings may span lines.
        lines.push_back(li);
        (void)lineStartsInString;
    }
    // Emit.
    std::string out;
    bool lastBlank = true;  // drop leading blank lines
    std::string prevText;
    for (size_t i = 0; i < lines.size(); ++i) {
        const auto& li = lines[i];
        if (li.verbatim) {  // inside a multi-line string or comment: unchanged
            out += li.text + "\n";
            lastBlank = li.text.empty();
            prevText = li.text;
            continue;
        }
        if (li.text.empty()) {
            if (lastBlank) continue;
            // no blank line right after an opening brace
            if (!prevText.empty() && prevText.back() == '{') continue;
            // look ahead: no blank line right before a closing brace
            size_t j = i + 1;
            while (j < lines.size() && lines[j].text.empty()) ++j;
            if (j < lines.size() && !lines[j].text.empty() && lines[j].text[0] == '}') continue;
            out += "\n";
            lastBlank = true;
            continue;
        }
        int level = li.depthBefore - li.closesFirst;
        if (level < 0) level = 0;
        out += std::string((size_t)level * 4, ' ') + li.text + "\n";
        lastBlank = false;
        prevText = li.text;
    }
    while (out.size() >= 2 && out[out.size() - 1] == '\n' && out[out.size() - 2] == '\n') out.pop_back();
    return out;
}

// yenc fmt [--check] files...
int runFormatter(int argc, char* argv[]) {
    bool check = false;
    std::vector<std::string> files;
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--check") check = true;
        else files.push_back(a);
    }
    if (files.empty()) {
        std::cerr << "usage: yenc fmt [--check] <file.yen>...\n";
        return 2;
    }
    int changed = 0;
    for (auto& f : files) {
        std::ifstream in(f);
        if (!in) { std::cerr << "yenc fmt: cannot read " << f << "\n"; return 1; }
        std::stringstream ss;
        ss << in.rdbuf();
        std::string before = ss.str();
        std::string after = formatYen(before);
        if (after == before) continue;
        changed++;
        if (check) {
            std::cout << f << ": not formatted\n";
        } else {
            std::ofstream outFile(f);
            outFile << after;
            std::cout << "formatted " << f << "\n";
        }
    }
    return check && changed ? 1 : 0;
}
