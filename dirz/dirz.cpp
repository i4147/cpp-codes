#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <iomanip>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <utility>
#include <unistd.h>
#include <vector>

namespace {
struct Directory {
    std::string name;
    std::uint64_t bytes = 0;
    bool skipped = false;
};

// d_type avoids a metadata lookup for most entries. Some filesystems return
// DT_UNKNOWN, so always fall back to lstat (which never follows symlinks).
unsigned char entry_type(const std::string& path, unsigned char type) {
    if (type != DT_UNKNOWN) return type;
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0) return DT_UNKNOWN;
    if (S_ISDIR(st.st_mode)) return DT_DIR;
    if (S_ISREG(st.st_mode)) return DT_REG;
    return DT_UNKNOWN;
}

bool ignored(const char* name) {
    return std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0 ||
           std::strcmp(name, ".git") == 0;
}

void add_saturated(std::uint64_t& total, std::uint64_t amount) {
    const auto max = std::numeric_limits<std::uint64_t>::max();
    total = amount > max - total ? max : total + amount;
}

std::uint64_t directory_size(const std::string& root) {
    std::uint64_t total = 0;
    std::vector<std::string> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        std::string current = std::move(stack.back());
        stack.pop_back();
        DIR* dir = opendir(current.c_str());
        if (!dir) continue;
        while (dirent* entry = readdir(dir)) {
            if (ignored(entry->d_name)) continue;
            std::string path = current + '/' + entry->d_name;
            const unsigned char type = entry_type(path, entry->d_type);
            if (type == DT_DIR) {
                stack.push_back(std::move(path));
            } else if (type == DT_REG) {
                struct stat st {};
                // Recheck the type in case an entry changed since readdir.
                if (lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
                    add_saturated(total, static_cast<std::uint64_t>(st.st_size));
            }
        }
        closedir(dir);
    }
    return total;
}

std::string format_size(std::uint64_t bytes) {
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    if (bytes < 1024) return std::to_string(bytes) + " B";
    double size = static_cast<double>(bytes);
    unsigned unit = 0;
    while (size >= 1024.0 && unit < 6) {
        size /= 1024.0;
        ++unit;
    }
    std::ostringstream out;
    out << std::fixed << std::setprecision(1) << size << ' ' << units[unit];
    return out.str();
}

void help(const char* program) {
    std::cout
        << "Usage: " << program << " [-s|--size] [-h|--help]\n\n"
        << "List the current directory's immediate subdirectories, sorted by name.\n\n"
        << "Options:\n"
        << "  -s, --size  Recursively sum regular-file sizes for each directory.\n"
        << "  -h, --help  Show this help and exit.\n\n"
        << "Examples:\n"
        << "  " << program << "             List directories in the current directory.\n"
        << "  " << program << " --size      List directories with their total sizes.\n"
        << "  (cd ~/storage && /path/to/dirlist -s)\n\n"
        << "Extra help:\n"
        << "  Top-level .git directories are shown dimmed in a terminal but are\n"
        << "  not scanned or counted. Nested .git entries and all symbolic links\n"
        << "  are skipped. Set NO_COLOR to disable terminal styling.\n"
        << "  Files directly in the current directory are not counted. Hidden\n"
        << "  directories other than .git are included. Inaccessible entries are\n"
        << "  silently skipped, so totals may be incomplete. Sizes are logical file\n"
        << "  sizes, not disk usage; hard links are counted once per directory entry.\n"
        << "  Sizes use binary units (1 KiB = 1024 bytes) and are rounded for display.\n"
        << "  A dash for size means skipped; totals exclude skipped directories.\n";
}
} // namespace

int main(int argc, char** argv) {
    bool show_size = false;
    bool end_options = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (!end_options && arg == "--") { end_options = true; continue; }
        if (!end_options && (arg == "-h" || arg == "--help")) { help(argv[0]); return 0; }
        if (!end_options && (arg == "-s" || arg == "--size")) { show_size = true; continue; }
        std::cerr << argv[0] << ": unrecognized argument: " << arg
                  << "\nTry '" << argv[0] << " --help' for usage.\n";
        return 2;
    }

    std::vector<Directory> directories;
    if (DIR* dir = opendir(".")) {
        while (dirent* entry = readdir(dir)) {
            if (std::strcmp(entry->d_name, ".") == 0 ||
                std::strcmp(entry->d_name, "..") == 0) continue;
            std::string path = std::string("./") + entry->d_name;
            if (entry_type(path, entry->d_type) == DT_DIR)
                directories.push_back({entry->d_name, 0, std::strcmp(entry->d_name, ".git") == 0});
        }
        closedir(dir);
    }
    std::sort(directories.begin(), directories.end(), [](const Directory& a, const Directory& b) {
        return a.name < b.name;
    });
    std::vector<std::string> sizes;
    std::size_t width = 0;
    std::uint64_t total = 0;
    const auto included = std::count_if(directories.begin(), directories.end(),
                                        [](const Directory& dir) { return !dir.skipped; });
    if (show_size) {
        sizes.reserve(directories.size());
        for (auto& dir : directories) {
            if (dir.skipped) {
                sizes.emplace_back("-");
                width = std::max(width, sizes.back().size());
                continue;
            }
            dir.bytes = directory_size(std::string("./") + dir.name);
            add_saturated(total, dir.bytes);
            sizes.push_back(format_size(dir.bytes));
            width = std::max(width, sizes.back().size());
        }
    }
    const bool color = isatty(STDOUT_FILENO) && std::getenv("NO_COLOR") == nullptr;
    for (std::size_t i = 0; i < directories.size(); ++i) {
        if (directories[i].skipped && color) std::cout << "\033[2m";
        std::cout << '-' << directories[i].name;
        if (show_size) std::cout << "  " << std::setw(static_cast<int>(width)) << sizes[i];
        if (directories[i].skipped && color) std::cout << "\033[0m";
        std::cout << '\n';
    }
    std::cout << "total:" << included << " dirs";
    if (show_size) std::cout << "  " << format_size(total);
    std::cout << '\n';
    return 0;
}
