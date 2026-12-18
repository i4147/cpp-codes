// lowercase.cpp — fast recursive file-lowercaser (C++17, pthread)
// Build: pkg install clang && clang++ -O3 -march=native -std=c++17 -pthread lowercase.cpp -o lowercase

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

static std::mutex rename_mtx;

static std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Produce a unique path (stem_1.ext, stem_2.ext, ...) — caller must hold rename_mtx
static fs::path unique_path(const fs::path& p) {
    fs::path parent = p.parent_path();
    std::string stem = p.stem().string();
    std::string ext  = p.extension().string();
    int n = 1;
    std::error_code ec;
    for (;;) {
        fs::path candidate = parent / (stem + "_" + std::to_string(n) + ext);
        if (!fs::exists(candidate, ec)) return candidate;
        ++n;
    }
}

static void process_file(const fs::path& path, std::string& out, bool dry_run) {
    std::error_code ec;
    fs::path actual = path;

    // Defensive parity with Python: if path missing, try fully lowercased path
    if (!fs::exists(actual, ec)) {
        fs::path lowered = to_lower(actual.string());
        if (!fs::exists(lowered, ec)) return;
        actual = lowered;
    }

    std::string name = actual.filename().string();
    std::string lower_name = to_lower(name);
    if (lower_name == name) return;                    // already lowercase

    fs::path new_path = actual.parent_path() / lower_name;
    std::string new_name_str;

    if (dry_run) {
        std::error_code e2;
        if (fs::exists(new_path, e2)) new_path = unique_path(new_path);
        new_name_str = new_path.filename().string();
    } else {
        std::lock_guard<std::mutex> lock(rename_mtx);
        if (fs::exists(new_path, ec)) new_path = unique_path(new_path);
        fs::rename(actual, new_path, ec);
        if (ec) return;                                // silently skip on failure
        new_name_str = new_path.filename().string();
    }

    out += name;
    out += " -> ";
    out += new_name_str;
    out += '\n';
}

static void print_help(const char* prog) {
    std::cout <<
R"(lowercase-files — recursively rename files to lowercase

USAGE:
    )" << prog << R"( [OPTIONS] [ANY_ARGS...]

DESCRIPTION:
    Renames files in the current directory to lowercase. By default only the
    direct children of the current directory are processed. If any non-option
    argument is provided (or -r / --recursive is given), the entire directory
    tree is scanned recursively, skipping .git directories and symlinks.

    This is a fast C++ port of the original Python script, optimized for
    Termux with multithreaded processing.

OPTIONS:
    -h, --help          Show this help message and exit
    -r, --recursive     Recursively process subdirectories
    -n, --dry-run       Show what would be renamed without renaming
    -q, --quiet         Suppress output

BEHAVIOR:
    • Only the file name (not the parent path) is lowercased.
    • Files already in lowercase are skipped.
    • If the target lowercase name already exists, a suffix (_1, _2, …) is
      appended to make the new name unique.
    • .git directories and symbolic links are skipped in recursive mode.
    • Symlinks are not followed and symlink entries are skipped.
    • Any non-option argument enables recursive mode (matching the original
      Python script's behavior).
    • Only ASCII characters A–Z are lowercased. Non-ASCII Unicode characters
      are left untouched.

EXAMPLES:
    # Lowercase all direct children of the current directory
    )" << prog << R"(

    # Recursively lowercase the entire tree (skip .git and symlinks)
    )" << prog << R"( -r

    # Same as above (any argument triggers recursive mode)
    )" << prog << R"( foo

    # Preview changes without renaming
    )" << prog << R"( -n

    # Recursive + dry run
    )" << prog << R"( -rn

    # Quiet mode (no output)
    )" << prog << R"( -q

BUILD (Termux):
    pkg install clang
    clang++ -O3 -march=native -std=c++17 -pthread lowercase.cpp -o lowercase
    chmod +x lowercase

NOTES:
    • Requires C++17 (std::filesystem).
    • On Termux, run `termux-setup-storage` once to allow access to shared
      storage (e.g. ~/storage/shared/Download).
    • Exit code 0 on success.

)";
}

int main(int argc, char** argv) {
    bool recursive = false;
    bool quiet     = false;
    bool dry_run   = false;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_help(argv[0]); return 0; }
        if (a == "-r" || a == "--recursive") recursive = true;
        else if (a == "-q" || a == "--quiet")     quiet = true;
        else if (a == "-n" || a == "--dry-run")   dry_run = true;
        else if (!a.empty() && a[0] != '-')       recursive = true; // parity with Python
    }

    fs::path cwd;
    try {
        cwd = fs::current_path();
    } catch (const std::exception& e) {
        std::cerr << "Error: cannot get current directory: " << e.what() << '\n';
        return 1;
    }

    std::vector<fs::path> files;
    std::error_code ec;

    if (recursive) {
        fs::recursive_directory_iterator it(
            cwd, fs::directory_options::skip_permission_denied, ec);
        fs::recursive_directory_iterator end;
        while (!ec && it != end) {
            const auto& entry = *it;
            const fs::path& p = entry.path();

            bool in_git = false;
            for (const auto& part : p) {
                if (part == ".git") { in_git = true; break; }
            }
            if (!in_git) {
                std::error_code e2;
                if (!entry.is_symlink(e2)) files.push_back(p);
            }
            it.increment(ec);
        }
    } else {
        fs::directory_iterator it(cwd, ec);
        fs::directory_iterator end;
        while (!ec && it != end) {
            files.push_back(it->path());
            it.increment(ec);
        }
    }

    if (files.empty()) return 0;

    // Single-file fast path
    if (files.size() == 1) {
        std::string buf;
        process_file(files[0], buf, dry_run);
        if (!quiet && !buf.empty()) std::cout << buf;
        return 0;
    }

    unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 4;
    unsigned n_threads = std::min<unsigned>(hw, static_cast<unsigned>(files.size()));

    std::atomic<size_t> idx{0};
    std::vector<std::string> buffers(n_threads);

    auto worker = [&](unsigned tid) {
        std::string& buf = buffers[tid];
        for (;;) {
            size_t i = idx.fetch_add(1, std::memory_order_relaxed);
            if (i >= files.size()) break;
            process_file(files[i], buf, dry_run);
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(n_threads);
    for (unsigned i = 0; i < n_threads; ++i) threads.emplace_back(worker, i);
    for (auto& t : threads) t.join();

    if (!quiet) {
        for (const auto& buf : buffers) {
            if (!buf.empty()) std::cout << buf;
        }
    }
    return 0;
}