#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <cstdlib>

namespace fs = std::filesystem;
static std::string gPrefix;

/* ---------- I/O helpers ---------- */
static bool readAll(const fs::path& p, std::string& out) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) return false;
    out = ss.str();
    return true;
}
static bool writeAll(const fs::path& p, const std::string& data) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    if (!data.empty()) out.write(data.data(), (std::streamsize)data.size());
    return out.good();
}
/* Fast path: only read first 2 bytes instead of whole file */
static bool startsWithShebang(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    char b[2];
    in.read(b, 2);
    return in.gcount() == 2 && b[0] == '#' && b[1] == '!';
}

/* ---------- shebang parsing ---------- */
// Returns byte offset just past every *consecutive* leading shebang line.
// Handles the "2 shebangs on line 1,2" edge case: consumes them all.
static size_t shebangEnd(const std::string& c, int* count) {
    size_t pos = 0;
    int n = 0;
    while (pos + 1 < c.size() && c[pos] == '#' && c[pos + 1] == '!') {
        size_t nl = c.find('\n', pos);
        if (nl == std::string::npos) { pos = c.size(); ++n; break; }
        pos = nl + 1;
        ++n;
    }
    if (count) *count = n;
    return pos;
}
static std::string detectEol(const std::string& c) {
    size_t nl = c.find('\n');
    if (nl == std::string::npos) return "\n";
    return (nl > 0 && c[nl - 1] == '\r') ? "\r\n" : "\n";
}
static std::string targetForExt(const std::string& ext) {
    if (ext == ".py")  return "#!" + gPrefix + "/bin/env python";
    if (ext == ".sh")  return "#!" + gPrefix + "/bin/bash";
    if (ext == ".zsh") return "#!" + gPrefix + "/bin/zsh";
    return "";
}

/* ---------- main ---------- */
int main(int argc, char** argv) {
    bool update = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-u" || a == "--update") update = true;
        else if (a == "-h" || a == "--help") {
            std::cout << "Usage: " << argv[0] << " [-u|--update]\n"
                      << "  (no flag)      strip leading shebang lines under '.'\n"
                      << "  -u, --update   replace/add shebang based on extension\n"
                      << "                 (.py, .sh, .zsh) using $PREFIX\n";
            return 0;
        } else {
            std::cerr << "Unknown argument: " << a << "\n";
            return 2;
        }
    }

    if (update) {
        const char* pref = std::getenv("PREFIX");
        if (!pref || !*pref) {
            std::cerr << "Error: PREFIX environment variable is not set\n";
            return 1;
        }
        gPrefix = pref;
    }

    std::error_code ec;
    int scanned = 0, modified = 0, errors = 0;

    for (fs::recursive_directory_iterator it(".", fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec))
    {
        if (ec) { std::cerr << "Error walking: " << ec.message() << "\n"; ec.clear(); ++errors; continue; }
        if (it->is_symlink(ec) || ec) { ec.clear(); continue; }           // skip symlinks
        if (!it->is_regular_file(ec) || ec) { ec.clear(); continue; }

        fs::path p = it->path();
        ++scanned;

        if (!update) {
            /* ---- strip mode: fast pre-check, then read whole only if needed ---- */
            if (!startsWithShebang(p)) continue;
            std::string content;
            if (!readAll(p, content)) { std::cerr << "Error reading: " << p << "\n"; ++errors; continue; }
            size_t off = shebangEnd(content, nullptr);
            if (off == 0) continue;
            if (!writeAll(p, content.substr(off))) { std::cerr << "Error writing: " << p << "\n"; ++errors; }
            else { ++modified; }
        } else {
            /* ---- update mode ---- */
            std::string target = targetForExt(p.extension().string());
            if (target.empty()) continue;

            std::string content;
            if (!readAll(p, content)) { std::cerr << "Error reading: " << p << "\n"; ++errors; continue; }

            int cnt = 0;
            size_t off = shebangEnd(content, &cnt);
            std::string eol = detectEol(content);
            std::string nw = (cnt > 0)
                ? target + eol + content.substr(off)
                : target + eol + content;

            if (nw != content) {
                if (!writeAll(p, nw)) { std::cerr << "Error writing: " << p << "\n"; ++errors; }
                else { ++modified; }
            }
        }
    }

    if (ec) { std::cerr << "Error walking directory: " << ec.message() << "\n"; ++errors; }

    std::cerr << "Scanned " << scanned << ", modified " << modified;
    if (errors) std::cerr << ", errors " << errors;
    std::cerr << "\n";
    return errors ? 1 : 0;
}