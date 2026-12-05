#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Rule {
    std::string name;  // Lowercase exact filename or directory name
    bool isDir;
};

struct Candidate {
    fs::path path;
    bool isDir;
    std::uintmax_t bytes;
};

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trim(std::string s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

std::uintmax_t directoryBytes(const fs::path& dir) {
    std::uintmax_t total = 0;
    std::error_code ec;

    fs::recursive_directory_iterator it(
        dir, fs::directory_options::skip_permission_denied, ec), end;

    for (; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        if (it->is_symlink(ec)) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec)) {
            const auto n = it->file_size(ec);
            if (!ec) total += n;
            ec.clear();
        }
    }
    return total;
}

int main(int argc, char* argv[]) {
    bool doDelete = false;
    fs::path root = fs::current_path();
    const fs::path rulesFile = "/sdcard/data/junk";

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-r") {
            doDelete = true;
        } else if (arg == "-d") {
            doDelete = true;
        } else if (arg == "--help") {
            std::cout << "Usage: cleanup [-d or -r] [directory]\n"
                         "Without -d or -r, only previews matching items.\n";
            return 0;
        } else {
            root = arg;
        }
    }

    std::error_code ec;
    root = fs::weakly_canonical(root, ec);
    if (ec || !fs::is_directory(root)) {
        std::cerr << "Invalid directory.\n";
        return 1;
    }

    // Common temporary, log, backup, and Windows executable/script extensions.
    const std::set<std::string> junkExtensions = {
        ".log", ".bak", ".save", ".tmp",
        ".exe", ".com", ".msi", ".scr",
        ".bat", ".cmd", ".ps1", ".vbs"
    };

    const std::set<std::string> junkNames = {
        ".cache.json",
        ".cache.db",
        "installed_packages_cache.txt",
        ".pydup.cache.json",
        ".pyfmt.cache.json"
    };

    std::vector<Rule> rules;
    std::ifstream input(rulesFile);
    if (input) {
        std::string line;
        while (std::getline(input, line)) {
            line = trim(line);
            if (line.empty() || line[0] == '#') continue;

            bool isDir = false;
            const auto marker = line.find("# dir");
            if (marker != std::string::npos) {
                isDir = true;
                line = trim(line.substr(0, marker));
            }

            if (!line.empty()) rules.push_back({lower(line), isDir});
        }
    } else {
        std::cerr << "Note: couldn't read " << rulesFile
                  << "; using built-in names and extensions only.\n";
    }

    std::atomic<bool> finished{false};
    const auto started = Clock::now();

    std::thread spinner([&] {
        const char frames[] = {'/', '_', '\\', '|'};
        std::size_t i = 0;
        while (!finished.load()) {
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
                Clock::now() - started).count();
            std::cerr << '\r' << frames[i++ % 4] << " Searching... "
                      << seconds << "s elapsed" << std::flush;
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
        }
    });

    std::vector<Candidate> candidates;
    fs::recursive_directory_iterator it(
        root, fs::directory_options::skip_permission_denied, ec), end;

    for (; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }

        const fs::path path = it->path();
        const std::string name = lower(path.filename().string());

        // Do not traverse symlinks.
        if (it->is_symlink(ec)) {
            it.disable_recursion_pending();
            continue;
        }

        const bool isDir = it->is_directory(ec);
        bool matched = isDir && name == "__pycache__";

        for (const auto& rule : rules) {
            if (rule.isDir == isDir && rule.name == name) {
                matched = true;
                break;
            }
        }

        if (!isDir && junkNames.count(name)) matched = true;

        if (!isDir) {
            const auto dot = name.rfind('.');
            if (dot != std::string::npos &&
                junkExtensions.count(name.substr(dot))) {
                matched = true;
            }
        }

        if (matched) {
            const std::uintmax_t bytes = isDir ? directoryBytes(path) : it->file_size(ec);
            candidates.push_back({path, isDir, ec ? 0 : bytes});
            ec.clear();

            // A matching directory will be removed as a whole; don't scan inside it.
            if (isDir) it.disable_recursion_pending();
        }
    }

    finished = true;
    spinner.join();

    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
        Clock::now() - started).count();

    std::uintmax_t totalBytes = 0;
    std::cout << "\n" << (doDelete ? "Removing" : "Preview (nothing deleted):")
              << '\n';

    for (const auto& item : candidates) {
        std::cout << (doDelete ? "  " : "  [would remove] ")
                  << item.path.string() << '\n';

        if (doDelete) {
            std::error_code removeError;
            if (item.isDir)
                fs::remove_all(item.path, removeError);
            else
                fs::remove(item.path, removeError);

            if (removeError) {
                std::cerr << "  Failed: " << removeError.message() << '\n';
            } else {
                totalBytes += item.bytes;
            }
        } else {
            totalBytes += item.bytes;
        }
    }

    const double kb = static_cast<double>(totalBytes) / 1024.0;
    std::cout << (doDelete ? "Space freed (estimated): " : "Potential space (estimated): ");
    if (kb >= 1024.0)
        std::cout << kb / 1024.0 << " MB\n";
    else
        std::cout << kb << " KB\n";

    std::cout << "Search completed in " << elapsed << " seconds.\n";
}
