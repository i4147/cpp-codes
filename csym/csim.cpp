#include <iostream>
#include <filesystem>
#include <string>
#include <vector>
#include <cstdlib>
#include <unistd.h>
#include <pwd.h>

namespace fs = std::filesystem;

// Color codes for terminal output
#define RESET   "\033[0m"
#define RED     "\033[31m"
#define GREEN   "\033[32m"
#define YELLOW  "\033[33m"
#define BLUE    "\033[34m"
#define BOLD    "\033[1m"

static void print_help(const char* prog) {
    std::cout << BOLD << "Usage: " << prog << " [OPTIONS]\n\n" << RESET;
    std::cout << "Creates extension-less symlinks for scripts in standard directories.\n\n";

    std::cout << BOLD << "Default directories processed:\n" << RESET;
    std::cout << "  ~/bashbin/*.sh     -> ~/bashbin/<name>\n";
    std::cout << "  ~/bashbin/*.zsh    -> ~/bashbin/<name>\n";
    std::cout << "  ~/bin/*.py         -> ~/bin/<name>\n";
    std::cout << "  ~/.local/bin/*.py  -> ~/.local/bin/<name>\n\n";

    std::cout << BOLD << "Options:\n" << RESET;
    std::cout << "  -h, --help         Show this help message and exit\n";
    std::cout << "  -n, --dry-run      Show what would be done without making changes\n";
    std::cout << "  -f, --force        Replace existing regular files with symlinks\n";
    std::cout << "  -v, --verbose      Print all actions (including skipped ones)\n";
    std::cout << "  -q, --quiet        Suppress non-error output\n";
    std::cout << "  -V, --version      Show version information\n\n";

    std::cout << BOLD << "Examples:\n" << RESET;
    std::cout << "  " << prog << "                # Process all default directories\n";
    std::cout << "  " << prog << " --dry-run      # Preview changes without applying them\n";
    std::cout << "  " << prog << " -f -v          # Force replace and show all actions\n\n";

    std::cout << BOLD << "Notes:\n" << RESET;
    std::cout << "  - If a symlink <name> already points to <name>.ext, it is skipped.\n";
    std::cout << "  - If <name> exists as a regular file, it is deleted and replaced\n";
    std::cout << "    with a symlink (equivalent to always-on force behavior).\n";
    std::cout << "  - Use --dry-run first if you are unsure.\n\n";

    std::cout << BOLD << "Termux tips:\n" << RESET;
    std::cout << "  Build:  clang++ -O2 -std=c++17 -o symlinker symlinker.cpp\n";
    std::cout << "  Install: cp symlinker $PREFIX/bin/\n";
}

static void print_version() {
    std::cout << "symlinker 1.0.0\n";
}

struct Options {
    bool dry_run = false;
    bool force   = false;
    bool verbose = false;
    bool quiet   = false;
};

static fs::path home_dir() {
    const char* h = std::getenv("HOME");
    if (h && *h) return fs::path(h);
    struct passwd* pw = getpwuid(getuid());
    if (pw && pw->pw_dir) return fs::path(pw->pw_dir);
    return fs::current_path();
}

static void process_dir(const fs::path& cwd,
                        const std::string& ext,
                        const Options& opt) {
    std::error_code ec;
    if (!fs::exists(cwd, ec) || !fs::is_directory(cwd, ec)) {
        if (opt.verbose && !opt.quiet)
            std::cerr << YELLOW << "Skip (missing dir): " << cwd << RESET << "\n";
        return;
    }

    std::vector<fs::path> targets;
    targets.reserve(64);

    for (auto& entry : fs::directory_iterator(cwd, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        const auto& p = entry.path();
        if (p.extension() == "." + ext && entry.is_regular_file(ec)) {
            targets.push_back(p);
        }
    }

    for (const auto& path : targets) {
        fs::path abs = fs::absolute(path);
        fs::path symlink_path = abs.parent_path() / abs.stem();
        const std::string target_name = abs.filename().string();
        const std::string link_name   = symlink_path.filename().string();

        std::error_code lec;
        bool link_exists = fs::exists(fs::symlink_status(symlink_path, lec));

        if (link_exists) {
            if (fs::is_symlink(symlink_path, lec)) {
                if (opt.verbose && !opt.quiet)
                    std::cout << BLUE << "Exists (symlink), skip: " << link_name << RESET << "\n";
                continue;
            }
            // Regular file exists
            if (!opt.force) {
                if (!opt.quiet)
                    std::cout << YELLOW << "Skip (regular file exists): " << link_name
                              << " (use --force to replace)" << RESET << "\n";
                continue;
            }
            if (opt.dry_run) {
                if (!opt.quiet)
                    std::cout << "[dry-run] " << GREEN << "Replace file + link: "
                              << link_name << " -> " << target_name << RESET << "\n";
                continue;
            }
            fs::remove(symlink_path, lec);
            if (lec) {
                std::cerr << RED << "Error removing " << symlink_path
                          << ": " << lec.message() << RESET << "\n";
                continue;
            }
        }

        if (opt.dry_run) {
            if (!opt.quiet)
                std::cout << "[dry-run] " << GREEN << "Create: "
                          << link_name << " -> " << target_name << RESET << "\n";
            continue;
        }

        fs::create_symlink(target_name, symlink_path, lec);
        if (lec) {
            std::cerr << RED << "Error creating symlink " << symlink_path
                      << ": " << lec.message() << RESET << "\n";
            continue;
        }

        if (!opt.quiet)
            std::cout << GREEN << "Created: " << link_name << " -> "
                      << target_name << RESET << "\n";
    }
}

int main(int argc, char** argv) {
    Options opt;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_help(argv[0]); return 0; }
        else if (a == "-V" || a == "--version") { print_version(); return 0; }
        else if (a == "-n" || a == "--dry-run") opt.dry_run = true;
        else if (a == "-f" || a == "--force")   opt.force   = true;
        else if (a == "-v" || a == "--verbose") opt.verbose = true;
        else if (a == "-q" || a == "--quiet")   opt.quiet   = true;
        else {
            std::cerr << RED << "Unknown option: " << a << RESET << "\n";
            std::cerr << "Try '" << argv[0] << " --help' for more information.\n";
            return 1;
        }
    }

    fs::path home = home_dir();
    fs::path bashbin = home / "bashbin";
    fs::path bin     = home / "bin";
    fs::path lobin   = home / ".local" / "bin";

    process_dir(bashbin, "sh",  opt);
    process_dir(bashbin, "zsh", opt);
    process_dir(bin,     "py",  opt);
    process_dir(lobin,   "py",  opt);

    return 0;
}