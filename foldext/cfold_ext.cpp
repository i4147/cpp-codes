// folderize.cpp - group files into folders named by extension
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

struct ExtStats {
    std::uint64_t count = 0;
    std::uintmax_t total_size = 0;
    std::vector<fs::path> files;
};

static std::string fsz(std::uintmax_t bytes) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double size = static_cast<double>(bytes);
    int i = 0;
    while (size >= 1024.0 && i < 4) {
        size /= 1024.0;
        ++i;
    }
    std::ostringstream os;
    os << std::fixed << std::setprecision(i == 0 ? 0 : 1) << size << ' ' << units[i];
    return os.str();
}

static std::string extension_key(const fs::path& p) {
    std::string ext = p.extension().string();
    if (ext.empty()) return "no_extension";
    ext.erase(0, 1);  // drop leading '.'
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

static bool has_git_part(const fs::path& p) {
    for (const auto& part : p) {
        if (part == ".git") return true;
    }
    return false;
}

static bool move_file(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::rename(from, to, ec);
    if (!ec) return true;
    // Fallback for cross-filesystem moves (e.g. internal storage to /sdcard)
    ec.clear();
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
    if (ec) return false;
    fs::remove(from, ec);
    return !ec;
}

std::pair<std::set<std::string>, std::map<std::string, ExtStats>>
folderize_by_extension(const fs::path& cwd) {
    const fs::path root = cwd;
    std::map<std::string, ExtStats> extension_stats;

    // Collect first so moving files doesn't disturb the iteration
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        const fs::path& path = it->path();
        const std::string name = path.filename().string();
        if (!name.empty() && name[0] == '.') continue;
        if (has_git_part(path)) continue;
        if (!fs::is_regular_file(path, ec)) continue;

        const std::string ext = extension_key(path);
        auto& s = extension_stats[ext];
        s.count++;
        s.total_size += fs::file_size(path, ec);
        s.files.push_back(path);
    }

    std::set<std::string> created_dirs;
    for (auto& [ext, stats] : extension_stats) {
        const fs::path target_dir = root / ext;
        fs::create_directories(target_dir, ec);
        created_dirs.insert(ext);

        for (const auto& path : stats.files) {
            if (path.parent_path() == target_dir) continue;

            fs::path target_path = target_dir / path.filename();
            int counter = 1;
            while (fs::exists(target_path, ec)) {
                target_path = target_dir / (path.stem().string() + "_" + std::to_string(counter) +
                                            path.extension().string());
                ++counter;
            }
            move_file(path, target_path);  // errors are ignored, like contextlib.suppress
        }
    }

    // Remove empty directories, deepest first (never the root)
    std::vector<fs::path> dirs;
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        if (it->is_directory(ec)) dirs.push_back(it->path());
    }
    std::sort(dirs.begin(), dirs.end(), [](const fs::path& a, const fs::path& b) {
        return std::distance(a.begin(), a.end()) > std::distance(b.begin(), b.end());
    });
    for (const auto& d : dirs) {
        if (d != root) fs::remove(d, ec);  // fails silently if not empty
    }

    std::uint64_t total_files = 0;
    std::uintmax_t total_size = 0;
    for (const auto& [ext, stats] : extension_stats) {
        total_files += stats.count;
        total_size += stats.total_size;
        std::cout << std::left << std::setw(15) << ext << " : " << std::right << std::setw(4) << stats.count
                  << (stats.count != 1 ? " files  " : " file   ") << std::setw(8) << fsz(stats.total_size)
                  << '\n';
    }
    std::cout << std::string(40, '-') << '\n';
    std::cout << std::left << std::setw(15) << "TOTAL" << " : " << std::right << std::setw(4) << total_files
              << " files  " << std::setw(8) << fsz(total_size) << '\n';
    std::cout << std::string(40, '=') << '\n';

    std::set<std::string> created_names(created_dirs);
    return {created_names, extension_stats};
}

int main() {
    std::error_code ec;
    const fs::path target_dir = fs::current_path(ec);
    auto [created_dirs, stats] = folderize_by_extension(target_dir);
    std::cout << "\nCreated " << created_dirs.size() << " extension folders.\n";
    return 0;
}
