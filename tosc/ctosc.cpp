// move_to_target.cpp
// Build (Termux):
//   pkg install clang
//   clang++ -O2 -std=c++17 -o move_to_target move_to_target.cpp
//
// If the linker complains about std::filesystem symbols, add -lc++fs.

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <glob.h>

namespace fs = std::filesystem;

static std::string prog_name;
static std::vector<std::pair<std::string, fs::path>> targets;

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

static void init_targets() {
    const char* home_env = std::getenv("HOME");
    fs::path h(home_env ? home_env : "");
    targets = {
        {"scripts archive",   h / "isaac/may/scripts"},
        {".local bin",        h / ".local/bin"},
        {"user site",         h / ".local/lib/python3.14/site-packages"},
        {"text utils repo",   h / "repos/text_utils"},
        {".cargo bin",        h / ".cargo/bin"},
        {"repos",             h / "repos"},
        {"repos",             h / "projects/py/dh/src/dh/txt"},
    };
}

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

static bool all_digits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) if (c < '0' || c > '9') return false;
    return true;
}

static std::string trim(const std::string& s) {
    auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// ---------------------------------------------------------------------------
// Help
// ---------------------------------------------------------------------------

static void print_help() {
    std::ostringstream ss;
    ss << "usage: " << prog_name << " TARGET_NUM [-f LISTFILE] [FILE ...]\n";
    ss << "       " << prog_name << " --help\n";
    ss << "\n";
    ss << "Move files into one of the predefined target directories.\n";
    ss << "\n";
    ss << "positional arguments:\n";
    ss << "  TARGET_NUM          number of the target directory (see TARGETS below)\n";
    ss << "\n";
    ss << "options:\n";
    ss << "  -f LISTFILE         read additional file patterns from LISTFILE, one\n";
    ss << "                      per line (blank lines and lines starting with '#'\n";
    ss << "                      are ignored)\n";
    ss << "  -h, --help          show this help message and exit\n";
    ss << "\n";
    ss << "TARGETS:\n";
    for (size_t i = 0; i < targets.size(); ++i) {
        std::string label = targets[i].first;
        if (label.size() < 20) label.append(20 - label.size(), ' ');
        ss << "  " << (i + 1) << ". " << label << " "
           << targets[i].second.string() << "\n";
    }
    ss << "\n";
    ss << "FILE arguments may be paths or glob patterns; matching files are moved\n";
    ss << "into the chosen target directory. If a file with the same name already\n";
    ss << "exists there, a unique name is generated instead of overwriting it.\n";
    ss << "\n";
    ss << "examples:\n";
    ss << "  " << prog_name << " 1 notes.txt report.pdf\n";
    ss << "  " << prog_name << " 2 '*.sh'\n";
    ss << "  " << prog_name << " 3 -f list.txt\n";
    ss << "  " << prog_name << "            # interactive target chooser\n";
    std::cout << ss.str();
}

// ---------------------------------------------------------------------------
// Target selection (mirrors choose_target)
// ---------------------------------------------------------------------------

static fs::path choose_target(const char* selector) {
    if (selector != nullptr) {
        std::string s(selector);
        if (all_digits(s)) {
            long n = std::strtol(s.c_str(), nullptr, 10);
            if (n >= 1 && n <= static_cast<long>(targets.size())) {
                return targets[n - 1].second;
            }
        }
        std::cerr << "invalid target choice: '" << s << "'\n";
        std::exit(1);
    }

    std::cerr << "choose a target path:\n";
    for (size_t i = 0; i < targets.size(); ++i) {
        std::cerr << "  " << (i + 1) << ". " << targets[i].first << "\n";
    }
    while (true) {
        // Prompt goes to stdout (like Python's input()), matching the original.
        std::cout << "1 2 3 4 5 6 ? " << std::flush;
        std::string c;
        if (!std::getline(std::cin, c)) std::exit(1);
        c = trim(c);
        if (all_digits(c)) {
            long n = std::strtol(c.c_str(), nullptr, 10);
            if (n >= 1 && n <= static_cast<long>(targets.size())) {
                return targets[n - 1].second;
            }
        }
        std::cerr << "invalid choice, try again\n";
    }
}

// ---------------------------------------------------------------------------
// Expand a single argument into concrete paths (mirrors i(a))
// ---------------------------------------------------------------------------

static std::vector<fs::path> expand_arg(const std::string& a) {
    std::error_code ec;
    fs::path g(a);
    if (fs::exists(g, ec)) {
        return {g};                       // literal existing path (file or dir)
    }

    std::vector<fs::path> result;
    glob_t gl{};
    int rc = glob(a.c_str(), 0, nullptr, &gl);
    if (rc == 0) {
        result.reserve(gl.gl_pathc);
        for (size_t i = 0; i < gl.gl_pathc; ++i) {
            fs::path p(gl.gl_pathv[i]);
            if (fs::is_regular_file(p, ec)) result.push_back(p);
        }
    }
    globfree(&gl);
    return result;
}

// ---------------------------------------------------------------------------
// Unique destination (stand-in for dh.unique_path)
// ---------------------------------------------------------------------------

static fs::path unique_path(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return p;

    const std::string stem = p.stem().string();
    const std::string ext  = p.extension().string();
    const fs::path parent  = p.parent_path();

    for (int i = 1; i < 100000; ++i) {
        fs::path q = parent / (stem + "-" + std::to_string(i) + ext);
        if (!fs::exists(q, ec)) return q;
    }
    return p; // give up; caller will attempt to move anyway
}

// ---------------------------------------------------------------------------
// Move (rename fast path, copy+delete fallback)
// ---------------------------------------------------------------------------

static bool move_path(const fs::path& src, const fs::path& dst, std::string& err) {
    std::error_code ec;
    fs::rename(src, dst, ec);
    if (!ec) return true;

    ec.clear();
    if (fs::is_directory(src, ec)) {
        fs::copy(src, dst, fs::copy_options::recursive, ec);
        if (ec) { err = ec.message(); return false; }
        fs::remove_all(src, ec);
        if (ec) { err = ec.message(); return false; }
        return true;
    }

    fs::copy_file(src, dst, ec);
    if (ec) { err = ec.message(); return false; }
    fs::remove(src, ec);
    if (ec) { err = ec.message(); return false; }
    return true;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

int main(int argc, char** argv) {
    init_targets();
    prog_name = fs::path(argv[0]).filename().string();

    if (argc < 2) { print_help(); return 0; }

    std::string first = argv[1];
    if (first == "-h" || first == "--help") { print_help(); return 0; }

    fs::path h = choose_target(argv[1]);

    std::vector<std::string> args;
    for (int i = 2; i < argc; ++i) args.emplace_back(argv[i]);

    if (args.empty()) {
        std::cerr << "usage: " << prog_name
                  << " TARGET_NUM [-f LISTFILE] [FILE ...]\n";
        std::cerr << "try '" << prog_name << " --help' for more information\n";
        return 1;
    }

    // ---- parse options (mirrors the original loop) ----
    std::vector<std::string> patterns;
    std::string listfile;
    bool has_listfile = false;

    size_t k = 0;
    while (k < args.size()) {
        const std::string& a = args[k];
        if (a == "-f") {
            if (k + 1 >= args.size()) {
                std::cerr << "-f requires an argument\n";
                return 1;
            }
            listfile = args[k + 1];
            has_listfile = true;
            k += 2;
            continue;
        }
        if (a == "-h" || a == "--help") { print_help(); return 0; }
        patterns.push_back(a);
        ++k;
    }

    if (has_listfile) {
        errno = 0;
        std::ifstream fh(listfile);
        if (!fh) {
            const char* msg = errno ? std::strerror(errno) : "unknown error";
            std::cerr << "cannot read " << listfile << ": " << msg << "\n";
            return 1;
        }
        std::string line;
        while (std::getline(fh, line)) {
            line = trim(line);
            if (line.empty() || line[0] == '#') continue;
            patterns.push_back(line);
        }
    }

    if (patterns.empty()) {
        std::cerr << "no files to move\n";
        return 1;
    }

    // ---- resolve every pattern to concrete paths ----
    std::vector<fs::path> all;
    for (const auto& p : patterns) {
        auto matches = expand_arg(p);
        if (matches.empty()) {
            std::cerr << "no matches: " << p << "\n";
            continue;
        }
        all.insert(all.end(), matches.begin(), matches.end());
    }

    // ---- move each one ----
    for (const auto& c_raw : all) {
        // Strip trailing separators so filename() matches Python's Path.name.
        std::string cs = c_raw.string();
        while (cs.size() > 1 && cs.back() == '/') cs.pop_back();
        fs::path c(cs);

        fs::path b = h / c.filename();
        std::error_code ec;
        if (fs::exists(b, ec)) b = unique_path(b);

        std::string err;
        if (!move_path(c, b, err)) {
            std::cerr << "cannot move " << c.string() << ": " << err << "\n";
            continue;
        }
        std::cout << c.filename().string() << " --> "
                  << b.filename().string() << "\n";
    }

    return 0;
}
