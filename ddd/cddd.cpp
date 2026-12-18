#include <algorithm>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef __unix__
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

constexpr const char* RESET       = "\x1b[0m";
constexpr const char* FILE_COLOR  = "\x1b[38;5;153m"; // light blue
constexpr const char* DIR_COLOR   = "\x1b[38;5;51m";  // cyan
constexpr const char* SIZE_COLOR  = "\x1b[38;5;213m"; // pink
constexpr const char* TOTAL_COLOR = "\x1b[38;5;87m";  // bright cyan
constexpr const char* DOTS_COLOR  = "\x1b[38;5;240m"; // dim blue-gray

struct Entry {
    std::string name;
    std::uintmax_t size;
    bool isDirectory;
};

std::uintmax_t directorySize(const fs::path& path) {
    std::uintmax_t total = 0;

    try {
        for (const auto& item : fs::recursive_directory_iterator(
                 path, fs::directory_options::skip_permission_denied)) {
            try {
                if (!item.is_symlink() && item.is_regular_file()) {
                    total += item.file_size();
                }
            } catch (const fs::filesystem_error&) {
            }
        }
    } catch (const fs::filesystem_error&) {
    }

    return total;
}

std::string formatSize(std::uintmax_t bytes) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double size = static_cast<double>(bytes);
    int unit = 0;

    while (size >= 1024.0 && unit < 4) {
        size /= 1024.0;
        ++unit;
    }

    std::ostringstream out;
    if (unit == 0) {
        out << bytes << " B";
    } else {
        out << std::fixed << std::setprecision(2) << size << ' ' << units[unit];
    }
    return out.str();
}

int terminalWidth() {
#ifdef __unix__
    winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        return ws.ws_col;
    }
#endif
    return 80;
}

int main(int argc, char* argv[]) {
    std::vector<Entry> entries;
    std::uintmax_t totalSize = 0;
    // Default: smallest first, biggest last. Pass -r to reverse.
    const bool reverse = argc > 1 && std::string(argv[1]) == "-r";

    try {
        for (const auto& item : fs::directory_iterator(
                 ".", fs::directory_options::skip_permission_denied)) {
            try {
                // Skip symlinks entirely — they'd otherwise show up with size 0,
                // and following them (via is_directory()/file_size()) could walk
                // outside the current directory or double-count files.
                if (item.is_symlink()) {
                    continue;
                }

                const bool isDir = item.is_directory();
                const std::uintmax_t size =
                    isDir ? directorySize(item.path()) : item.file_size();

                totalSize += size;

                std::string name = item.path().filename().string();
                if (isDir) name += '/';

                entries.push_back({name, size, isDir});
            } catch (const fs::filesystem_error&) {
            }
        }
    } catch (const fs::filesystem_error& e) {
        std::cerr << "Error reading current directory: " << e.what() << '\n';
        return 1;
    }

    std::sort(entries.begin(), entries.end(),
              [reverse](const Entry& a, const Entry& b) {
                  if (a.size != b.size) {
                      // Default: ascending (biggest last). -r flips it.
                      return reverse ? a.size > b.size : a.size < b.size;
                  }
                  return a.name < b.name;
              });

    // One column short of the terminal width so the last character
    // never wraps onto the next line.
    const std::size_t lineWidth =
        static_cast<std::size_t>(std::max(terminalWidth() - 1, 20));

    const std::string totalLabel = "total size";
    const std::size_t minGap = 5;

    // Widest size string decides where the size column starts.
    std::size_t sizeWidth = formatSize(totalSize).size();
    for (const auto& entry : entries) {
        sizeWidth = std::max(sizeWidth, formatSize(entry.size).size());
    }

    // Space available for names before the minimum gap to the size column.
    const std::size_t nameWidth =
        lineWidth > sizeWidth + minGap ? lineWidth - sizeWidth - minGap : 1;

    auto printRow = [&](const std::string& name, std::uintmax_t size,
                        const char* nameColor, const char* sizeColor) {
        std::string shownName = name;
        if (shownName.size() > nameWidth) {
            if (nameWidth >= 3) {
                shownName = shownName.substr(0, nameWidth - 3) + "...";
            } else {
                shownName = shownName.substr(0, nameWidth);
            }
        }

        const std::string sizeStr = formatSize(size);
        const std::size_t used = shownName.size() + sizeStr.size();
        const std::size_t dots = lineWidth > used ? lineWidth - used : 1;

        std::cout << nameColor << shownName << RESET
                  << DOTS_COLOR << std::string(dots, '.') << RESET
                  << sizeColor << sizeStr << RESET << '\n';
    };

    for (const auto& entry : entries) {
        printRow(entry.name, entry.size,
                 entry.isDirectory ? DIR_COLOR : FILE_COLOR, SIZE_COLOR);
    }

    printRow(totalLabel, totalSize, TOTAL_COLOR, TOTAL_COLOR);
    return 0;
}