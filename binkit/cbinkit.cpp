// binmaint.cpp: maintain Termux scripts in ~/bin, ~/bashbin and ~/.local/bin
// Build: clang++ -std=c++17 -O2 -Wall -Wextra binmaint.cpp -o binmaint
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace fs = std::filesystem;

struct Stats {
    unsigned removed = 0, created = 0, modified = 0, executable = 0;
    unsigned skipped = 0, errors = 0;
};

// Write a temporary file next to the original, then atomically replace it.
bool replace_file(const fs::path& path, const std::string& data, mode_t mode, std::string& error) {
    std::string pattern = (path.parent_path() / ".binmaint-XXXXXX").string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    int fd = mkstemp(name.data());
    if (fd < 0) { error = std::strerror(errno); return false; }
    bool ok = true;
    size_t offset = 0;
    while (offset < data.size()) {
        ssize_t n = write(fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = n < 0 ? std::strerror(errno) : "short write"; ok = false; break; }
        offset += static_cast<size_t>(n);
    }
    if (ok && fchmod(fd, mode) != 0) { error = std::strerror(errno); ok = false; }
    if (close(fd) != 0 && ok) { error = std::strerror(errno); ok = false; }
    if (ok && rename(name.data(), path.c_str()) != 0) { error = std::strerror(errno); ok = false; }
    if (!ok) unlink(name.data());
    return ok;
}

int main(int argc, char** argv) {
    bool dry = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-n" || arg == "-d" || arg == "--dry-run") dry = true;
        else if (arg == "-h" || arg == "--help") {
            std::cout << "Usage: binmaint [-n|--dry-run]\n"
                      << "Remove broken symlinks and maintain .py, .sh and .zsh scripts\n"
                      << "directly in ~/bin, ~/bashbin and ~/.local/bin.\n";
            return 0;
        } else { std::cerr << "Unknown option: " << arg << '\n'; return 2; }
    }
    const char* home = std::getenv("HOME");
    if (!home || !*home) { std::cerr << "HOME is not set\n"; return 1; }
    const std::map<std::string, std::string> rules = {
        {".py", "#!/data/data/com.termux/files/usr/bin/env python"},
        {".sh", "#!/data/data/com.termux/files/usr/bin/bash"},
        {".zsh", "#!/data/data/com.termux/files/usr/bin/zsh"}
    };
    const std::vector<fs::path> dirs = {fs::path(home)/"bin", fs::path(home)/"bashbin", fs::path(home)/".local/bin"};
    Stats st;
    auto report_error = [&](const fs::path& p, const std::string& message) {
        ++st.errors; std::cerr << "Error: " << p.filename().string() << ": " << message << '\n';
    };
    const std::string prefix = dry ? "Would " : "";
    for (const auto& dir : dirs) {
        std::error_code ec;
        fs::directory_iterator it(dir, ec), end;
        if (ec) {
            if (ec != std::errc::no_such_file_or_directory) report_error(dir, ec.message());
            continue;
        }
        std::vector<fs::path> entries, broken, planned;
        for (; it != end; it.increment(ec)) {
            if (ec) { report_error(dir, ec.message()); break; }
            entries.push_back(it->path());
        }
        if (ec) report_error(dir, ec.message());
        std::sort(entries.begin(), entries.end());
        for (const auto& p : entries) {
            ec.clear();
            auto s = fs::symlink_status(p, ec);
            if (ec) { report_error(p, ec.message()); continue; }
            if (!fs::is_symlink(s)) continue;
            ec.clear();
            auto target = fs::status(p, ec);
            if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory ||
                (!ec && target.type() == fs::file_type::not_found)) {
                if (!dry) {
                    ec.clear(); fs::remove(p, ec);
                    if (ec) { report_error(p, ec.message()); continue; }
                }
                broken.push_back(p); ++st.removed;
                std::cout << prefix << "Remove broken link: " << p.filename().string() << '\n';
            } else if (ec) report_error(p, ec.message());
        }
        for (const auto& p : entries) {
            auto rule = rules.find(p.extension().string());
            if (rule == rules.end() || std::find(broken.begin(), broken.end(), p) != broken.end()) continue;
            struct stat info{};
            if (lstat(p.c_str(), &info) != 0) { report_error(p, std::strerror(errno)); continue; }
            if (!S_ISREG(info.st_mode)) continue; // never follow script symlinks
            if (info.st_size > 16 * 1024 * 1024) {
                ++st.skipped; std::cout << "Skipped (over 16 MiB): " << p.filename().string() << '\n'; continue;
            }
            std::ifstream in(p, std::ios::binary);
            if (!in) { report_error(p, "cannot open"); continue; }
            std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (in.bad()) { report_error(p, "read failed"); continue; }
            if (data.find('\0') != std::string::npos) {
                ++st.skipped; std::cout << "Skipped (binary): " << p.filename().string() << '\n'; continue;
            }
            auto nl = data.find('\n');
            std::string first = data.substr(0, nl);
            std::string eol = !first.empty() && first.back() == '\r' ? "\r\n" : "\n";
            std::string updated;
            if (first.compare(0, 2, "#!") == 0)
                updated = rule->second + eol + (nl == std::string::npos ? "" : data.substr(nl + 1));
            else updated = rule->second + eol + data;
            bool changed = updated != data;
            bool need_exec = !(info.st_mode & S_IXUSR);
            mode_t mode = (info.st_mode & 07777) | S_IXUSR;
            if (!dry && changed) {
                std::string message;
                if (!replace_file(p, updated, mode, message)) { report_error(p, message); continue; }
            } else if (!dry && need_exec && chmod(p.c_str(), mode) != 0) {
                report_error(p, std::strerror(errno)); continue;
            }
            if (changed) { ++st.modified; std::cout << prefix << "Fix shebang: " << p.filename().string() << '\n'; }
            if (need_exec) { ++st.executable; std::cout << prefix << "Make executable: " << p.filename().string() << '\n'; }
            fs::path link = p.parent_path() / p.stem();
            if (std::find(planned.begin(), planned.end(), link) != planned.end()) {
                ++st.skipped; std::cout << "Skipped (name already planned): " << link.filename().string() << '\n'; continue;
            }
            bool removed_in_dry_run = dry && std::find(broken.begin(), broken.end(), link) != broken.end();
            ec.clear();
            auto status = removed_in_dry_run ? fs::file_status(fs::file_type::not_found) : fs::symlink_status(link, ec);
            if (ec && ec != std::errc::no_such_file_or_directory) { report_error(link, ec.message()); continue; }
            if (fs::exists(status)) {
                if (fs::is_symlink(status)) {
                    ec.clear(); auto dest = fs::read_symlink(link, ec);
                    if (ec) { report_error(link, ec.message()); continue; }
                    if (dest == p.filename()) continue;
                }
                ++st.skipped; std::cout << "Skipped (name exists): " << link.filename().string() << '\n'; continue;
            }
            if (!dry) {
                ec.clear(); fs::create_symlink(p.filename(), link, ec);
                if (ec) { report_error(link, ec.message()); continue; }
            }
            planned.push_back(link); ++st.created;
            std::cout << prefix << "Create link: " << link.filename().string() << " -> " << p.filename().string() << '\n';
        }
    }
    std::cout << '\n' << (dry ? "Planned" : "Summary") << ": removed " << st.removed
              << ", created " << st.created << ", modified " << st.modified
              << ", executable " << st.executable << ", skipped " << st.skipped
              << ", errors " << st.errors << '\n';
    return st.errors ? 1 : 0;
}
