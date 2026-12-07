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

constexpr const char* RESET   = "\033[0m";
constexpr const char* WHITE   = "\033[97m";
constexpr const char* BLUE    = "\033[94m";
constexpr const char* YELLOW  = "\033[93m";
constexpr const char* GREEN   = "\033[92m";
constexpr const char* DIM     = "\033[2m";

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
                // Skip files that cannot be accessed.
            }
        }
    } catch (const fs::filesystem_error&) {
        // Return the size accumulated so far.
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
    const bool reverse = argc > 1 && std::string(argv[1]) == "-r";
    try {
        for (const auto& item : fs::directory_iterator(
                 ".", fs::directory_options::skip_permission_denied)) {
            try {
                const bool isDir = item.is_directory();
                const std::uintmax_t size =
                    isDir ? directorySize(item.path()) : item.file_size();

                totalSize += size;

                std::string name = item.path().filename().string();
                if (isDir) name += '/';

                entries.push_back({name, size, isDir});
            } catch (const fs::filesystem_error&) {
                // Skip entries whose details cannot be read.
            }
        }
    } catch (const fs::filesystem_error& e) {
        std::cerr << "Error reading current directory: " << e.what() << '\n';
        return 1;
    }

    std::sort(entries.begin(), entries.end(),
              [reverse](const Entry& a, const Entry& b) {
                  if (a.size != b.size) {
                      return reverse ? a.size < b.size : a.size > b.size;
                  }
                  return a.name < b.name;
              });

    const int width = terminalWidth();
    const std::string totalLabel = "total size";

    // Compute the widest size string and the widest name we can afford.
    std::size_t sizeWidth = formatSize(totalSize).size();
    for (const auto& entry : entries) {
        sizeWidth = std::max(sizeWidth, formatSize(entry.size).size());
    }

    // Minimum gap (dots) between name and size.
    const std::size_t minGap = 3;

    // Available space for the name = terminal width - size column - min gap.
    std::size_t nameWidth = static_cast<std::size_t>(width);
    if (nameWidth > sizeWidth + minGap) {
        nameWidth -= sizeWidth + minGap;
    } else {
        nameWidth = 1;
    }

    // But don't make the name column wider than the widest actual name
    // (so on wide terminals the dots don't stretch unnecessarily).
    std::size_t longestName = totalLabel.size();
    for (const auto& entry : entries) {
        longestName = std::max(longestName, entry.name.size());
    }
    nameWidth = std::min(nameWidth, longestName);

    // If everything fits, the row ends exactly at `width`.
    // Otherwise the row is longer than the terminal and will wrap.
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

        const std::size_t dots = nameWidth - shownName.size() + minGap;
        const std::string sizeStr = formatSize(size);
        const std::size_t pad =
            sizeWidth > sizeStr.size() ? sizeWidth - sizeStr.size() : 0;

        std::cout << nameColor << shownName << RESET
                  << DIM << std::string(dots, '.') << RESET
                  << std::string(pad, ' ')
                  << sizeColor << sizeStr << RESET << '\n';
    };

    for (const auto& entry : entries) {
        printRow(entry.name, entry.size,
                 entry.isDirectory ? BLUE : WHITE, YELLOW);
    }

    printRow(totalLabel, totalSize, GREEN, GREEN);
    return 0;
}