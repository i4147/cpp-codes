// paste.cpp — clipboard → file writer for Termux (C++17 port)
//
// Build (Termux):
//   pkg install clang
//   clang++ -std=c++17 -O2 -o paste paste.cpp
//
// Notes vs. the Python original:
//   * libcst is not available in C++, so the Python "normalization" used for the
//     equivalence check is a lightweight, string-aware comment stripper plus a
//     docstring heuristic (module level + def/class bodies whose header is on a
//     single line). This is intentionally conservative: false negatives just
//     mean the "identical content" notice is not printed, never data loss.
//   * dh.atomic_write is reimplemented: temp file in the same directory,
//     fsync, rename, fsync(dir), permissions preserved.

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;
using std::string;
using std::vector;

// --------------------------------------------------------------------------
// constants
// --------------------------------------------------------------------------

static const std::map<string, string>& termux_shebangs() {
    static const std::map<string, string> m = {
        {"python", "#!/data/data/com.termux/files/usr/bin/env python"},
        {"bash",   "#!/data/data/com.termux/files/usr/bin/bash"},
        {"sh",     "#!/data/data/com.termux/files/usr/bin/sh"},
        {"zsh",    "#!/data/data/com.termux/files/usr/bin/zsh"},
        {"rust",   "#!/data/data/com.termux/files/home/.cargo/bin/rust-script"},
    };
    return m;
}

static const std::map<string, string>& extension_map() {
    static const std::map<string, string> m = {
        {".py", "python"}, {".sh", "bash"}, {".zsh", "zsh"},
        {".bash", "bash"}, {".rs", "rust"},
    };
    return m;
}

static const std::set<string>& script_extensions() {
    static const std::set<string> s = {".py", ".sh", ".rs", ".zsh"};
    return s;
}

static fs::path home_dir() {
    const char* h = std::getenv("HOME");
    if (h && *h) return fs::path(h);
    if (const passwd* pw = ::getpwuid(::getuid())) return fs::path(pw->pw_dir);
    return fs::path("/data/data/com.termux/files/home");
}

static const std::set<fs::path>& script_dirs() {
    static const std::set<fs::path> s = [] {
        fs::path h = home_dir();
        std::set<fs::path> out;
        std::error_code ec;
        const fs::path cands[] = {h / "bin", h / "bashbin",
                                  h / ".local" / "bin", h / ".cargo" / "bin"};
        for (const auto& p : cands) out.insert(fs::weakly_canonical(p, ec));
        return out;
    }();
    return s;
}

static fs::path archive_dir() {
    static const fs::path p = home_dir() / "isaac" / "may" / "scripts";
    return p;
}

// --------------------------------------------------------------------------
// small string helpers
// --------------------------------------------------------------------------

static string to_lower(string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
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
static string strip(const string& s) { return rstrip(lstrip(s)); }

static size_t indent_of(const string& line) {
    size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    return i;
}

static string join(const vector<string>& v, const string& sep) {
    string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

// Python str.splitlines() semantics for \n, \r\n and \r (no trailing empty line
// for a trailing terminator).
static vector<string> split_lines(const string& s) {
    vector<string> out;
    if (s.empty()) return out;
    string cur;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '\n') {
            out.push_back(cur);
            cur.clear();
        } else if (c == '\r') {
            if (i + 1 < s.size() && s[i + 1] == '\n') ++i;
            out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// --------------------------------------------------------------------------
// python normalization (comment strip + docstring strip, heuristic)
// --------------------------------------------------------------------------

// Remove '#' comments while tracking single/triple quoted strings.
static string strip_python_comments(const string& src) {
    string out;
    out.reserve(src.size());
    size_t i = 0, n = src.size();
    char quote = 0;        // open single-line quote, 0 = none
    char triple = 0;       // open triple quote char, 0 = none
    while (i < n) {
        char c = src[i];
        if (triple) {
            if (c == '\\' && i + 1 < n) { out += c; out += src[i + 1]; i += 2; continue; }
            if (c == triple && i + 2 < n && src[i + 1] == triple && src[i + 2] == triple) {
                out.append(3, c);
                i += 3;
                triple = 0;
                continue;
            }
            out += c;
            ++i;
            continue;
        }
        if (quote) {
            if (c == '\\' && i + 1 < n) { out += c; out += src[i + 1]; i += 2; continue; }
            if (c == quote) quote = 0;
            out += c;
            ++i;
            continue;
        }
        if (c == '#') {                      // comment: drop to EOL
            while (i < n && src[i] != '\n') ++i;
            continue;
        }
        if (c == '"' || c == '\'') {
            if (i + 2 < n && src[i + 1] == c && src[i + 2] == c) {
                triple = c;
                out.append(3, c);
                i += 3;
                continue;
            }
            quote = c;
            out += c;
            ++i;
            continue;
        }
        out += c;
        ++i;
    }
    return out;
}

// Number of lines forming a leading docstring starting at index i, or 0.
static size_t docstring_span(const vector<string>& lines, size_t i) {
    string t = lstrip(lines[i]);
    if (t.empty()) return 0;
    size_t j = 0;
    while (j < t.size() && j < 2 && std::strchr("rRbBuUfF", t[j])) ++j;
    if (j >= t.size()) return 0;
    const char q = t[j];
    if (q != '"' && q != '\'') return 0;

    const bool triple = (j + 2 < t.size() && t[j + 1] == q && t[j + 2] == q);
    if (!triple) {
        string r = rstrip(t);
        if (r.size() < j + 2) return 0;
        if (r.back() != q) return 0;
        return 1;
    }

    size_t pos = j + 3;
    size_t line = i;
    while (true) {
        const string& cur = (line == i) ? t : lines[line];
        size_t k = cur.find(string(3, q), pos);
        if (k != string::npos) {
            string rest = strip(cur.substr(k + 3));
            return rest.empty() ? (line - i + 1) : 0;
        }
        ++line;
        if (line >= lines.size()) return 0;
        pos = 0;
    }
}

// Drop leading docstrings at module level and at the top of def/class bodies.
static vector<string> strip_docstrings(const vector<string>& lines) {
    vector<bool> drop(lines.size(), false);
    std::set<long long> used_prev;
    bool module_done = false;
    static const std::regex def_or_class(R"(^(?:async\s+)?(?:def|class)\s)");

    for (size_t i = 0; i < lines.size(); ++i) {
        if (drop[i] || strip(lines[i]).empty()) continue;

        long long p = static_cast<long long>(i) - 1;
        while (p >= 0 && (drop[static_cast<size_t>(p)] || strip(lines[static_cast<size_t>(p)]).empty()))
            --p;

        bool candidate = false;
        if (p < 0) {
            candidate = !module_done;
        } else {
            const string& prev_line = lines[static_cast<size_t>(p)];
            const string prev = strip(prev_line);
            if (!prev.empty() && prev.back() == ':' &&
                indent_of(lines[i]) > indent_of(prev_line) &&
                std::regex_search(prev, def_or_class) &&
                used_prev.find(p) == used_prev.end()) {
                candidate = true;
            }
        }
        if (!candidate) continue;

        size_t span = docstring_span(lines, i);
        if (span == 0) continue;
        for (size_t k = i; k < i + span; ++k) drop[k] = true;
        if (p < 0) module_done = true; else used_prev.insert(p);
        i += span - 1;
    }

    vector<string> out;
    out.reserve(lines.size());
    for (size_t i = 0; i < lines.size(); ++i)
        if (!drop[i]) out.push_back(lines[i]);
    return out;
}

static string normalize_python_code(const string& source) {
    vector<string> lines = split_lines(strip_python_comments(source));
    for (auto& l : lines) l = rstrip(l);
    lines = strip_docstrings(lines);

    vector<string> collapsed;
    bool prev_blank = false;
    for (const auto& l : lines) {
        bool blank = l.empty();
        if (blank && prev_blank) continue;
        collapsed.push_back(l);
        prev_blank = blank;
    }
    return strip(join(collapsed, "\n"));
}

static string strip_shell_or_generic(const string& text) {
    vector<string> out;
    vector<string> lines = split_lines(text);
    for (size_t i = 0; i < lines.size(); ++i) {
        string s = strip(lines[i]);
        if (i == 0 && s.rfind("#!", 0) == 0) continue;
        if (!s.empty() && s[0] == '#') continue;
        out.push_back(s);
    }
    return strip(join(out, "\n"));
}

static bool is_content_equivalent(const string& old_content, const string& new_content,
                                  const string& filename) {
    if (to_lower(fs::path(filename).extension().string()) == ".py")
        return normalize_python_code(old_content) == normalize_python_code(new_content);
    return strip_shell_or_generic(old_content) == strip_shell_or_generic(new_content);
}

// --------------------------------------------------------------------------
// clipboard / language / shebang
// --------------------------------------------------------------------------

static string get_clipboard_content() {
    FILE* pipe = ::popen("termux-clipboard-get 2>/dev/null", "r");
    if (!pipe) {
        std::cerr << "Error: termux-clipboard-get not found\n";
        std::exit(1);
    }
    string out;
    char buf[8192];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, pipe)) > 0) out.append(buf, n);
    int status = ::pclose(pipe);
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code != 0) {
        if (code == 127)
            std::cerr << "Error: termux-clipboard-get not found\n";
        else
            std::cerr << "Failed to read clipboard: exit status " << code << "\n";
        std::exit(1);
    }
    return out;
}

static string get_language_from_extension(const string& filename) {
    string ext = to_lower(fs::path(filename).extension().string());
    auto it = extension_map().find(ext);
    return it == extension_map().end() ? string("bash") : it->second;
}

static string detect_language(const string& content, const string& filename) {
    vector<string> lines = split_lines(content);
    const string first = lines.empty() ? string() : strip(lines[0]);

    if (first.rfind("#!", 0) == 0) {
        const string sl = to_lower(first);
        if (sl.find("python") != string::npos) return "python";
        if (sl.find("zsh") != string::npos) return "zsh";
        if (sl.find("bash") != string::npos) return "bash";
        if (sl.find("rust") != string::npos || sl.find("rustc") != string::npos ||
            sl.find("cargo") != string::npos)
            return "rust";
        static const std::regex sh_re(R"((?:^|[\s/])sh$)");
        if (std::regex_search(sl, sh_re)) return "sh";
    }

    if (!lstrip(content).empty()) {
        static const std::regex rust_re(
            R"(^\s*(?:fn\s+\w+|use\s+std::|pub\s+(?:fn|struct|enum|mod)\b|#\[(?:tokio::main|test)\]))",
            std::regex::multiline);
        static const std::regex python_re(
            R"(^\s*(?:def\s+\w+|async\s+def\s+\w+|class\s+\w+|from\s+\S+\s+import\b|import\s+\S+))",
            std::regex::multiline);
        static const std::regex zsh_re(
            R"(^\s*(?:autoload\b|zparseopts\b|compdef\b|emulate\s+-L\s+zsh\b|typeset\s+-[A-Za-z]*[A-Z]))",
            std::regex::multiline);
        static const std::regex bash_re(
            R"(^\s*(?:\[\[|\bdeclare\s+-[a-zA-Z]+|\breadarray\b|\bmapfile\b|\bshopt\b|function\s+\w+\s*\(\)))",
            std::regex::multiline);

        if (std::regex_search(content, rust_re)) return "rust";
        if (std::regex_search(content, python_re)) return "python";
        if (std::regex_search(content, zsh_re)) return "zsh";
        if (std::regex_search(content, bash_re)) return "bash";
    }
    return get_language_from_extension(filename);
}

static string replace_shebang(const string& content, const string& lang) {
    vector<string> lines = split_lines(content);
    if (!lines.empty() && lines[0].rfind("#!", 0) == 0) lines.erase(lines.begin());
    lines.insert(lines.begin(), termux_shebangs().at(lang));
    string result = join(lines, "\n");
    if (result.empty() || result.back() != '\n') result += '\n';
    return result;
}

// --------------------------------------------------------------------------
// filesystem helpers
// --------------------------------------------------------------------------

static void archive_existing_file(const fs::path& path) {
    std::error_code ec;
    if (!fs::exists(path, ec)) return;

    fs::path adir = archive_dir();
    fs::create_directories(adir, ec);

    fs::path archive_path = adir / path.filename();
    int counter = 1;
    while (fs::exists(archive_path, ec)) {
        archive_path = adir / (path.stem().string() + "_" + std::to_string(counter) +
                               path.extension().string());
        ++counter;
    }

    fs::rename(path, archive_path, ec);
    if (ec) {
        // fall back for cross-device moves
        std::error_code ec2;
        fs::copy_file(path, archive_path, fs::copy_options::overwrite_existing, ec2);
        if (!ec2) fs::remove(path, ec2);
        if (ec2) {
            std::cerr << "❌ Failed to archive: " << ec.message() << "\n";
            std::exit(1);
        }
    }
    std::cout << "📦 Archived to: " << archive_path.string() << "\n";
}

static void create_symlink(const fs::path& script_path) {
    if (to_lower(script_path.extension().string()) == ".rs") return;

    fs::path link = script_path.parent_path() / script_path.stem();
    std::error_code ec;

    if (fs::exists(link, ec) && fs::is_symlink(link, ec)) fs::remove(link, ec);
    if (!fs::exists(link, ec)) {
        fs::create_symlink(script_path, link, ec);
        if (ec)
            std::cerr << "  ⚠️  Symlink failed: " << ec.message() << "\n";
        else
            std::cout << "  → Symlink: " << link.filename().string() << "\n";
    }
}

static bool is_target_script(const fs::path& output_path) {
    fs::path parent = output_path.parent_path();
    if (parent.empty()) parent = ".";
    std::error_code ec;
    fs::path target_dir = fs::weakly_canonical(parent, ec);

    bool in_script_dir = script_dirs().count(target_dir) > 0 || target_dir.filename() == "bin";
    string ext = to_lower(output_path.extension().string());
    return in_script_dir && script_extensions().count(ext) > 0;
}

// Atomic write: temp file in the same directory + fsync + rename.
static void atomic_write(const fs::path& path, const string& content) {
    fs::path dir = path.parent_path();
    if (dir.empty()) dir = ".";
    std::error_code ec;
    fs::create_directories(dir, ec);

    string tmpl = (dir / ("." + path.filename().string() + ".XXXXXX")).string();
    vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');

    int fd = ::mkstemp(buf.data());
    if (fd < 0)
        throw std::runtime_error(string("mkstemp: ") + std::strerror(errno));
    fs::path tmp(buf.data());

    try {
        size_t off = 0;
        while (off < content.size()) {
            ssize_t n = ::write(fd, content.data() + off, content.size() - off);
            if (n < 0) {
                if (errno == EINTR) continue;
                throw std::runtime_error(string("write: ") + std::strerror(errno));
            }
            off += static_cast<size_t>(n);
        }

        struct stat st {};
        mode_t mode = (::stat(path.c_str(), &st) == 0) ? (st.st_mode & 07777) : 0644;
        ::fchmod(fd, mode);

        if (::fsync(fd) != 0) throw std::runtime_error(string("fsync: ") + std::strerror(errno));
        if (::close(fd) != 0) throw std::runtime_error(string("close: ") + std::strerror(errno));
        fd = -1;

        if (::rename(tmp.c_str(), path.c_str()) != 0)
            throw std::runtime_error(string("rename: ") + std::strerror(errno));

        int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
        if (dfd >= 0) { ::fsync(dfd); ::close(dfd); }
    } catch (...) {
        if (fd >= 0) ::close(fd);
        ::unlink(tmp.c_str());
        throw;
    }
}

// --------------------------------------------------------------------------
// main
// --------------------------------------------------------------------------

int main(int argc, char** argv) {
    vector<string> args;
    bool archive = false;
    for (int i = 1; i < argc; ++i) {
        string a = argv[i];
        if (a == "-a") archive = true;
        else args.push_back(a);
    }
    if (args.size() != 1) {
        std::cerr << "Usage: " << argv[0] << " [-a] <filename>\n";
        return 1;
    }

    const string filename = args[0];
    const fs::path output_path(filename);
    const bool script_mode = is_target_script(output_path);

    bool has_existing = false;
    string existing_content;
    std::error_code ec;
    if (fs::exists(output_path, ec)) {
        std::ifstream in(output_path, std::ios::binary);
        if (in) {
            existing_content.assign(std::istreambuf_iterator<char>(in),
                                    std::istreambuf_iterator<char>());
            has_existing = true;
        } else {
            std::cerr << "Warning: could not read existing file: " << std::strerror(errno) << "\n";
        }
    }

    if (archive && fs::exists(output_path, ec)) archive_existing_file(output_path);

    string content = get_clipboard_content();

    if (strip(content).empty()) {
        if (script_mode)
            content = termux_shebangs().at(get_language_from_extension(filename)) + "\n\n";
        else
            content = "\n";
    } else if (script_mode) {
        const string lang = detect_language(content, filename);
        content = replace_shebang(content, lang);
    }

    if (has_existing && is_content_equivalent(existing_content, content, filename)) {
        std::cout << "ℹ️ Target file '" << output_path.string()
                  << "' already exists and the new content is identical "
                     "(ignoring shebang, comments, and docstrings).\n";
    }

    try {
        atomic_write(output_path, content);
    } catch (const std::exception& e) {
        std::cerr << "Error writing file: " << e.what() << "\n";
        return 1;
    }

    if (script_mode) {
        if (::chmod(output_path.c_str(), 0755) != 0)
            std::cerr << "Warning: chmod failed: " << std::strerror(errno) << "\n";
        create_symlink(output_path);
    }

    return 0;
}
