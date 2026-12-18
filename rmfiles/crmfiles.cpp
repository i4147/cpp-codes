// removelist.cpp — delete files listed in a list file, then delete the list file itself.
// Termux build:  clang++ -std=c++17 -O2 -s -o removelist removelist.cpp
//
// NOTE: symlinks to regular files are followed by std::filesystem::is_regular_file(),
//       so they are treated as removable. Size accounting reports the *target* size
//       (as reported by std::filesystem::file_size); actual freed space for a symlink
//       is smaller. Conservative behaviour, not a correctness bug for normal files.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

static constexpr const char* DEFAULT_LIST = "list.txt";

static void print_help(const char* prog) {
    std::cout
        << "Usage: " << prog << " [OPTIONS] [LIST_FILE]\n\n"
        << "Delete regular files named in LIST_FILE (one per line), then delete LIST_FILE\n"
        << "itself if it lives in the current directory. Lines starting with '#' and blank\n"
        << "lines are skipped. For safety, only entries that point directly at a top-level\n"
        << "file in the current directory are deleted; nested paths (e.g. 'dir/file') are\n"
        << "skipped with a warning.\n\n"
        << "ARGUMENTS\n"
        << "  LIST_FILE             Path to the list file (default: " << DEFAULT_LIST << ")\n\n"
        << "OPTIONS\n"
        << "  -h, --help            Show this help and exit\n"
        << "  -n, --dry-run         Preview only; do not delete anything\n"
        << "  -k, --keep-list       Keep LIST_FILE (do not delete it)\n"
        << "  -q, --quiet           Suppress per-file status output\n"
        << "  -c, --comments        Treat lines starting with '#' as filenames (default: skip)\n"
        << "      --no-size         Skip size accounting (faster on slow storage)\n\n"
        << "OUTPUT\n"
        << "  Progress goes to stdout; warnings/errors go to stderr.\n"
        << "  Final summary reports:\n"
        << "    * total files removed, split into listed files and the list file itself\n"
        << "    * number of listed entries that were missing\n"
        << "    * number of entries skipped (e.g. nested paths)\n"
        << "    * total space freed in B / KB / MB / GB / TB\n\n"
        << "EXIT STATUS\n"
        << "  0  success\n"
        << "  1  list file missing/unreadable, or cwd unavailable\n"
        << "  2  invalid command-line usage\n\n"
        << "EXAMPLES\n"
        << "  " << prog << "                     # process ./list.txt\n"
        << "  " << prog << " files.txt           # process ./files.txt\n"
        << "  " << prog << " -n files.txt        # preview only\n"
        << "  " << prog << " --keep-list files.txt\n"
        << "  " << prog << " -q biglist.txt      # summary only\n";
}

static std::string human_size(std::uintmax_t bytes) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(bytes);
    int i = 0;
    while (v >= 1024.0 && i < 4) {
        v /= 1024.0;
        ++i;
    }
    std::ostringstream oss;
    if (i == 0) {
        oss << bytes << " B";
    } else {
        oss << std::fixed << std::setprecision(2) << v << ' ' << units[i];
    }
    return oss.str();
}

static std::string trim(const std::string& s) {
    std::size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    std::size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

int main(int argc, char** argv) {
    std::string list_name = DEFAULT_LIST;
    bool dry_run        = false;
    bool keep_list      = false;
    bool quiet          = false;
    bool calc_size      = true;
    bool treat_hash     = false;   // -c : treat '#' lines as filenames
    bool list_given     = false;

    // ---- parse argv (hand-rolled for zero-overhead startup; small & fast in Termux) ----
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_help(argv[0]); return 0; }
        else if (a == "-n" || a == "--dry-run")     dry_run   = true;
        else if (a == "-k" || a == "--keep-list")   keep_list = true;
        else if (a == "-q" || a == "--quiet")       quiet     = true;
        else if (a == "-c" || a == "--comments")    treat_hash = true;
        else if (a == "--no-size")                  calc_size = false;
        else if (a.size() > 1 && a[0] == '-') {
            std::cerr << "Error: unknown option: " << a << "\n"
                      << "Try '" << argv[0] << " --help' for usage.\n";
            return 2;
        } else {
            if (list_given) {
                std::cerr << "Error: more than one LIST_FILE argument\n";
                return 2;
            }
            list_name  = a;
            list_given = true;
        }
    }

    // ---- validate list file ----
    fs::path list_file(list_name);
    std::error_code ec;
    if (!fs::is_regular_file(list_file, ec)) {
        std::cerr << "Error: list file not found: " << list_file << "\n";
        return 1;
    }
    std::ifstream in(list_file);
    if (!in) {
        std::cerr << "Error: cannot read list file: " << list_file << "\n";
        return 1;
    }

    fs::path cwd = fs::current_path(ec);
    if (ec) {
        std::cerr << "Error: cannot get current directory: " << ec.message() << "\n";
        return 1;
    }
    fs::path cwd_canon = fs::weakly_canonical(cwd, ec);

    // ---- pass 1: process each listed name ----
    std::uintmax_t removed_listed = 0;
    std::uintmax_t missing        = 0;
    std::uintmax_t skipped        = 0;
    std::uintmax_t bytes_listed   = 0;

    std::string raw;
    while (std::getline(in, raw)) {
        std::string name = trim(raw);
        if (name.empty()) continue;
        if (!treat_hash && name[0] == '#') continue;

        fs::path target = cwd / name;

        // Safety: only delete files whose *parent* resolves to cwd (top-level)
        fs::path parent_canon = fs::weakly_canonical(target.parent_path(), ec);
        if (ec || parent_canon != cwd_canon) {
            if (!quiet) std::cerr << "skipping (not top-level): " << name << "\n";
            ++skipped;
            continue;
        }

        std::error_code stat_ec;
        if (!fs::is_regular_file(target, stat_ec)) {
            if (!quiet) std::cerr << "not found: " << name << "\n";
            ++missing;
            continue;
        }

        std::uintmax_t sz = 0;
        if (calc_size) {
            std::error_code se;
            sz = fs::file_size(target, se);
            if (se) sz = 0;
        }

        if (dry_run) {
            if (!quiet) std::cout << "would remove: " << name << "\n";
        } else {
            std::error_code re;
            if (!fs::remove(target, re)) {
                std::cerr << "failed to remove: " << name
                          << " (" << (re ? re.message() : "unknown error") << ")\n";
                continue;
            }
            if (!quiet) std::cout << "removed: " << name << "\n";
        }
        ++removed_listed;
        bytes_listed += sz;
    }
    in.close();

    // ---- pass 2: delete the list file itself (only if it lives in cwd) ----
    bool list_removed_sep  = false;   // removed by pass 2 (i.e. not via the list contents)
    std::uintmax_t bytes_list_file = 0;

    if (!keep_list) {
        std::error_code check_ec;
        // If the list file was already deleted in pass 1 (edge case: it was listed in itself),
        // do nothing; it was already counted in removed_listed / bytes_listed.
        if (fs::is_regular_file(list_file, check_ec)) {
            fs::path list_abs = fs::absolute(list_file, check_ec);
            if (!check_ec) {
                fs::path list_parent_canon =
                    fs::weakly_canonical(list_abs.parent_path(), check_ec);
                if (!check_ec && list_parent_canon == cwd_canon) {
                    if (calc_size) {
                        std::error_code se;
                        bytes_list_file = fs::file_size(list_file, se);
                        if (se) bytes_list_file = 0;
                    }
                    if (dry_run) {
                        if (!quiet)
                            std::cout << "would remove list file: "
                                      << list_file.filename().string() << "\n";
                        list_removed_sep = true;
                    } else {
                        std::error_code re;
                        if (fs::remove(list_file, re)) {
                            if (!quiet)
                                std::cout << "removed list file: "
                                          << list_file.filename().string() << "\n";
                            list_removed_sep = true;
                        } else {
                            std::cerr << "failed to remove list file: "
                                      << list_file.filename().string()
                                      << " (" << (re ? re.message() : "unknown error")
                                      << ")\n";
                        }
                    }
                }
            }
        }
    }

    // ---- summary (now includes the list file removal in the total) ----
    std::uintmax_t total_removed = removed_listed + (list_removed_sep ? 1u : 0u);
    std::uintmax_t total_bytes   = bytes_listed + (list_removed_sep ? bytes_list_file : 0u);

    std::cout << "\nDone. " << total_removed << " removed";
    if (list_removed_sep) {
        std::cout << " (" << removed_listed << " listed files + list file)";
    }
    std::cout << ", " << missing << " not found";
    if (skipped) std::cout << ", " << skipped << " skipped";
    std::cout << ".\n";

    if (calc_size) {
        std::cout << "Space freed: " << human_size(total_bytes);
        if (list_removed_sep && bytes_list_file > 0 && bytes_listed > 0) {
            std::cout << " (" << human_size(bytes_listed) << " listed + "
                      << human_size(bytes_list_file) << " list file)";
        }
        std::cout << "\n";
    }

    return 0;
}