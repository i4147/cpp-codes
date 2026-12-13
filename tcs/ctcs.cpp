// paste2.cpp — clipboard file writer for Termux (C++17 port)
//
// Build (Termux):
//   pkg install clang
//   clang++ -std=c++17 -O2 -o paste2 paste2.cpp
//
// Limitations vs. the Python original:
//   -m/--mangle and -x/--strip require libcst (Python AST/codegen). They are
//   not natively available in C++; the tool prints the same warning the Python
//   version uses when libcst is absent, and copies the file unchanged.

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <regex>
#include <string>
#include <vector>

#include <sys/wait.h>

namespace fs = std::filesystem;
using std::string;
using std::vector;

static const char* TEXT1 =
    "Add any recommended features & flags, while preserving orig behaviour, "
    "final code must pass ty (typechecker) and mypy without error, "
    "Return full refactored code in one markdown block";

// --------------------------------------------------------------------------
// string helpers
// --------------------------------------------------------------------------

static string lstrip(const string& s) {
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return s.substr(i);
}

static string rstrip(const string& s) {
    size_t i = s.size();
    while (i > 0 && std::isspace(static_cast<unsigned char>(s[i - 1]))) --i;
    return s.substr(0, i);
}

static string strip_(const string& s) { return rstrip(lstrip(s)); }

// Python str.splitlines(keepends=True) — handles \n, \r\n, \r.
static vector<string> splitlines_keepends(const string& s) {
    vector<string> out;
    size_t i = 0, n = s.size();
    while (i < n) {
        size_t start = i;
        while (i < n && s[i] != '\n' && s[i] != '\r') ++i;
        if (i < n) {
            if (s[i] == '\r' && i + 1 < n && s[i + 1] == '\n') i += 2;
            else i += 1;
        }
        out.push_back(s.substr(start, i - start));
    }
    return out;
}

[[noreturn]] static void die(const string& msg, int code = 1) {
    std::cerr << msg << "\n";
    std::exit(code);
}

// --------------------------------------------------------------------------
// Python module docstring detection (heuristic, mirrors ast semantics)
// --------------------------------------------------------------------------
//
// Returns the 0-based exclusive line index to cut through, or -1 if the first
// statement is not a plain str docstring.

static int find_module_docstring_end(const vector<string>& lines) {
    size_t i = 0;
    while (i < lines.size()) {
        string t = lines[i];
        while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
        string stripped = strip_(t);
        if (stripped.empty() || stripped[0] == '#') { ++i; continue; }
        break;
    }
    if (i >= lines.size()) return -1;

    string line = lines[i];
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();

    size_t pos = 0;
    while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos]))) ++pos;

    // Python 3 docstring prefixes: only u/U/r/R (no b/B/f/F).
    size_t p = pos;
    while (p < line.size()) {
        char c = line[p];
        if (c == 'r' || c == 'R' || c == 'u' || c == 'U') { ++p; continue; }
        break;
    }
    if (p >= line.size()) return -1;
    char q = line[p];
    if (q != '"' && q != '\'') return -1;

    const bool triple = (p + 2 < line.size() && line[p + 1] == q && line[p + 2] == q);

    if (!triple) {
        size_t j = p + 1;
        while (j < line.size()) {
            if (line[j] == '\\') { j += 2; continue; }
            if (line[j] == q) {
                string rest = strip_(line.substr(j + 1));
                if (rest.empty() || rest[0] == '#') return static_cast<int>(i) + 1;
                return -1;
            }
            ++j;
        }
        return -1;
    }

    const string triple_str(3, q);
    const size_t search_from = p + 3;
    for (size_t ln = i; ln < lines.size(); ++ln) {
        string cur = lines[ln];
        while (!cur.empty() && (cur.back() == '\n' || cur.back() == '\r')) cur.pop_back();
        size_t pos2 = (ln == i) ? search_from : 0;
        while (true) {
            size_t found = cur.find(triple_str, pos2);
            if (found == string::npos) break;
            size_t bs = 0;
            for (size_t k = found; k > 0 && cur[k - 1] == '\\'; --k) ++bs;
            if (bs % 2 == 0) {  // not escaped
                string rest = strip_(cur.substr(found + 3));
                if (rest.empty() || rest[0] == '#') return static_cast<int>(ln) + 1;
                return -1;
            }
            pos2 = found + 1;
        }
    }
    return -1;
}

static string strip_default(const string& source) {
    vector<string> lines = splitlines_keepends(source);
    if (!lines.empty() && lines[0].rfind("#!", 0) == 0) lines.erase(lines.begin());
    int end = find_module_docstring_end(lines);
    if (end > 0) lines.erase(lines.begin(), lines.begin() + end);
    string out;
    for (auto& l : lines) out += l;
    return out;
}

// --------------------------------------------------------------------------
// Python file detection (mirrors is_python_file)
// --------------------------------------------------------------------------

static bool is_python_file(const fs::path& path, const string& source) {
    string ext = path.extension().string();
    for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".py") return true;
    if (ext.empty()) {
        static const std::regex marker(
            R"(^\s*(?:def\s+\w+|async\s+def\s+\w+|class\s+\w+|from\s+\S+\s+import\b|import\s+\S+))",
            std::regex::multiline);
        return std::regex_search(source, marker);
    }
    return false;
}

// --------------------------------------------------------------------------
// clipboard
// --------------------------------------------------------------------------

static bool send_to_clipboard(const string& text) {
    FILE* pipe = ::popen("termux-clipboard-set", "w");
    if (!pipe) {
        std::cerr << "Warning: failed to invoke termux-clipboard-set\n";
        return false;
    }
    (void)std::fwrite(text.data(), 1, text.size(), pipe);
    int status = ::pclose(pipe);
    if (!WIFEXITED(status)) {
        std::cerr << "Warning: termux-clipboard-set terminated abnormally\n";
        return false;
    }
    const int code = WEXITSTATUS(status);
    if (code == 127) {
        std::cerr << "Warning: 'termux-clipboard-set' not found; skipping clipboard copy. "
                     "Install the Termux:API app and run: pkg install termux-api\n";
        return false;
    }
    if (code != 0) {
        std::cerr << "Warning: failed to copy to clipboard (exit " << code << ")\n";
        return false;
    }
    return true;
}

// --------------------------------------------------------------------------
// argument parsing (argparse.parse_intermixed_args style)
// --------------------------------------------------------------------------

struct Args {
    fs::path path;
    vector<long long> lines;
    bool select = false;
    bool orig = false;
    bool mangle = false;
    bool strip_flag = false;
};

static void print_help(const char* prog) {
    std::cout <<
        "Usage: " << prog << " <path> [start [end]] [-m|--mangle | -x]\n"
        "       " << prog << " <path> -s <line> [<line> ...] [-m|--mangle | -x]\n"
        "  start/end  1-based inclusive line range (end defaults to last line)\n"
        "  -s         copy only the listed lines, in the order given\n"
        "  --orig     send a .py file untouched (disables the default shebang +\n"
        "             module-docstring stripping)\n"
        "  -m,--mangle\n"
        "             compress Python code (strip docstrings/comments/annotations,\n"
        "             shorten local names) and append a usage prompt.\n"
        "             C++ port: not supported (requires libcst); copies as-is.\n"
        "  -x         strip comments, docstrings, shebang, and __future__ imports\n"
        "             from a Python file using libcst (formatting preserved).\n"
        "             C++ port: not supported (requires libcst); copies as-is.\n"
        "\n"
        "By default, a whole .py file has its shebang line and module docstring\n"
        "stripped before copying; use --orig to copy it untouched.\n"
        "Without -m/-x, other content is copied as-is.\n";
}

static Args parse_args(int argc, char** argv) {
    Args a;
    vector<string> files;
    bool end_of_opts = false;

    for (int i = 1; i < argc; ++i) {
        const string x = argv[i];

        if (!end_of_opts) {
            if (x == "--") { end_of_opts = true; continue; }
            if (x == "-h" || x == "--help") { print_help(argv[0]); std::exit(0); }
            if (x == "-s" || x == "--select") { a.select = true; continue; }
            if (x == "-o" || x == "--orig") { a.orig = true; continue; }
            if (x == "-m" || x == "--mangle") { a.mangle = true; continue; }
            if (x == "-x" || x == "--strip") { a.strip_flag = true; continue; }
            if (x.size() > 1 && x[0] == '-') {
                std::cerr << "usage: " << argv[0]
                          << " [-h] [-s] [-o] [-m] [-x] path [LINE ...]\n"
                          << argv[0] << ": error: unrecognized arguments: " << x << "\n";
                std::exit(2);
            }
        }

        char* endp = nullptr;
        long long v = std::strtoll(x.c_str(), &endp, 10);
        if (!x.empty() && endp && *endp == '\0') a.lines.push_back(v);
        else files.push_back(x);
    }

    if (files.empty()) {
        std::cerr << "usage: " << argv[0]
                  << " [-h] [-s] [-o] [-m] [-x] path [LINE ...]\n"
                  << argv[0] << ": error: the following arguments are required: path\n";
        std::exit(2);
    }
    if (files.size() > 1) {
        std::cerr << argv[0] << ": error: unrecognized arguments:";
        for (size_t i = 1; i < files.size(); ++i) std::cerr << " " << files[i];
        std::cerr << "\n";
        std::exit(2);
    }
    a.path = files[0];
    return a;
}

// --------------------------------------------------------------------------
// payload building (mirrors build_payload)
// --------------------------------------------------------------------------

static string build_payload(const fs::path& path, const string& source,
                            bool ranged, const Args& args) {
    if (args.orig) return source;
    const bool py = is_python_file(path, source);

    if (!(args.mangle || args.strip_flag) && (ranged || !py)) return source;

    if (!(args.mangle || args.strip_flag)) {
        string s = strip_default(source);
        while (!s.empty() && s.back() == '\n') s.pop_back();
        return s + "\n";
    }

    if (!(ranged || py)) {
        std::cerr << "Note: -m/-x only apply to Python files; copied as-is.\n";
        return source;
    }

    // libcst unavailable in C++ — match HAS_LIBCST == False behaviour.
    std::cerr << "Warning: libcst required for -m/--mangle and -x/--strip; copied as-is. "
                 "Install with: pip install libcst\n";
    return source;
}

// --------------------------------------------------------------------------
// main
// --------------------------------------------------------------------------

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    const Args args = parse_args(argc, argv);

    if (!fs::is_regular_file(args.path))
        die("Error: File not found at '" + args.path.string() + "'");

    string text;
    {
        std::ifstream in(args.path, std::ios::binary);
        if (!in) die("Error reading '" + args.path.string() + "': " + std::strerror(errno));
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (in.bad()) die("Error reading '" + args.path.string() + "'");
    }

    const vector<string> lines = splitlines_keepends(text);
    const long long total = static_cast<long long>(lines.size());

    string source;
    bool ranged = false;

    if (args.select) {
        if (args.lines.empty()) die("Error: -s needs at least one line number.");
        vector<long long> bad;
        for (auto n : args.lines) if (n < 1 || n > total) bad.push_back(n);
        if (!bad.empty()) {
            string b = "[";
            for (size_t i = 0; i < bad.size(); ++i) {
                if (i) b += ", ";
                b += std::to_string(bad[i]);
            }
            b += "]";
            die("Error: line(s) " + b + " out of range. File has " +
                std::to_string(total) + " lines.");
        }
        for (auto n : args.lines) source += lines[static_cast<size_t>(n - 1)];
        ranged = true;
    } else if (args.lines.empty()) {
        source = text;
    } else if (args.lines.size() == 1) {
        const long long n = args.lines[0];
        if (n < 1 || n > total)
            die("Error: line (" + std::to_string(n) + ") out of range. File has " +
                std::to_string(total) + " lines.");
        source = lines[static_cast<size_t>(n - 1)];
        ranged = true;
    } else if (args.lines.size() == 2) {
        const long long start = args.lines[0], end = args.lines[1];
        if (start < 1 || start > total)
            die("Error: start line (" + std::to_string(start) + ") out of range. File has " +
                std::to_string(total) + " lines.");
        if (end < start || end > total)
            die("Error: end line (" + std::to_string(end) +
                ") must be between start line and " + std::to_string(total) + ".");
        for (long long k = start; k <= end; ++k)
            source += lines[static_cast<size_t>(k - 1)];
        ranged = true;
    } else {
        die("Error: expected at most [start [end]] without -s.");
    }

    if (source.empty()) die("No content selected to copy.");

    const string payload = build_payload(args.path, source, ranged, args);
    const bool ok = send_to_clipboard(payload);
    std::cerr << "Processed " << payload.size() << " chars (original " << source.size()
              << "); " << (ok ? "clipboard OK" : "clipboard unavailable") << ".\n";
    return 0;
}
