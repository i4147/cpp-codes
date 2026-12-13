// pnr.cpp - Fast C++17 port of the Python pnr rename tool.
// Build: ./build.sh  (or: clang++ -O2 -std=c++17 -o pnr pnr.cpp)

#include <algorithm>
#include <cctype>
#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>
#include <unistd.h>

namespace fs = std::filesystem;

static const std::unordered_set<std::string> SKIP_DIRS = {
    ".cache", ".git", ".hg", ".idea", ".mypy_cache", ".nox",
    ".pytest_cache", ".ropeproject", ".ruff_cache", ".svn",
    ".tox", ".vscode", "__pycache__"
};

static inline bool starts_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

static void on_sigint(int) {
    const char msg[] = "\nOperation cancelled by user.\n";
    ssize_t r = ::write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)r;
    ::_exit(1);
}

static bool should_skip(const fs::path& p) {
    std::error_code ec;
    if (fs::is_symlink(p, ec)) return true;
    for (const auto& part : p) {
        if (SKIP_DIRS.count(part.string())) return true;
    }
    return false;
}

static fs::path unique_path(fs::path p) {
    std::error_code ec;
    if (!fs::exists(p, ec) || ec) return p;
    const std::string stem   = p.stem().string();
    const std::string suffix = p.extension().string();
    const fs::path parent    = p.parent_path();
    int counter = 1;
    for (;;) {
        fs::path candidate = parent / (stem + "_" + std::to_string(counter) + suffix);
        std::error_code ec2;
        if (!fs::exists(candidate, ec2) || ec2) return candidate;
        ++counter;
    }
}

static std::string replace_all(const std::string& s,
                               const std::string& from,
                               const std::string& to) {
    if (from.empty()) return s;
    std::string out;
    out.reserve(s.size());
    std::size_t pos = 0;
    for (;;) {
        std::size_t found = s.find(from, pos);
        if (found == std::string::npos) {
            out.append(s, pos, std::string::npos);
            return out;
        }
        out.append(s, pos, found - pos);
        out.append(to);
        pos = found + from.size();
    }
}

static bool all_whitespace(const std::string& s) {
    for (unsigned char c : s) {
        if (!std::isspace(c)) return false;
    }
    return true;
}

static bool list_dir(const fs::path& dir, std::vector<fs::path>& out) {
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec) return false;
    const fs::directory_iterator end;
    while (it != end) {
        out.push_back(it->path());
        it.increment(ec);
        if (ec) { out.clear(); return false; }
    }
    return true;
}

static int rename_names(const std::string& from, const std::string& to,
                        bool dry_run, bool recursive, const fs::path& dir) {
    int count = 0;
    std::vector<fs::path> items;
    if (!list_dir(dir, items)) {
        std::cerr << "Permission denied: " << dir.string() << "\n";
        return count;
    }

    for (auto& item : items) {
        if (should_skip(item)) continue;
        const std::string old_name = item.filename().string();
        std::string new_name = replace_all(old_name, from, to);
        if (new_name != old_name) {
            if (all_whitespace(new_name)) {
                std::cout << "Skipping '" << old_name
                          << "': new name would be empty\n";
            } else {
                fs::path new_path = dir / new_name;
                std::error_code ec;
                if (fs::exists(new_path, ec)) new_path = unique_path(new_path);

                if (dry_run) {
                    std::cout << "[DRY RUN] Would rename: " << old_name
                              << " -> " << new_name << "\n";
                } else {
                    std::error_code rec;
                    fs::rename(item, new_path, rec);
                    if (rec) {
                        std::cerr << "Error renaming '" << old_name
                                  << "': " << rec.message() << "\n";
                    } else {
                        std::cout << old_name << " -> " << new_name << "\n";
                        ++count;
                        item = new_path;
                    }
                }
            }
        }
        if (recursive) {
            std::error_code ec;
            if (fs::is_directory(item, ec) && !ec) {
                count += rename_names(from, to, dry_run, recursive, item);
            }
        }
    }
    return count;
}

static int rename_by_template(const std::string& tmpl,
                              bool dry_run, bool recursive,
                              const fs::path& dir,
                              const std::string& exe_name) {
    int count = 0;
    std::vector<fs::path> files;

    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec) {
        std::cerr << "Permission denied: " << dir.string() << "\n";
        return count;
    }
    const fs::directory_iterator end;
    while (it != end) {
        std::error_code fec;
        if (it->is_regular_file(fec) && !fec) {
            fs::path p = it->path();
            if (!should_skip(p) && p.filename().string() != exe_name) {
                files.push_back(std::move(p));
            }
        }
        it.increment(ec);
        if (ec) {
            std::cerr << "Permission denied: " << dir.string() << "\n";
            return count;
        }
    }

    if (!files.empty()) {
        std::sort(files.begin(), files.end(),
                  [](const fs::path& a, const fs::path& b) {
                      return a.native() < b.native();
                  });

        const std::size_t n = files.size();
        int padding = 1;
        if (n >= 1000)      padding = 4;
        else if (n >= 100)  padding = 3;
        else if (n >= 10)   padding = 2;

        for (std::size_t i = 0; i < n; ++i) {
            const fs::path& path = files[i];
            std::string num = std::to_string(i + 1);
            if (static_cast<int>(num.size()) < padding) {
                num.insert(0, static_cast<std::size_t>(padding) - num.size(), '0');
            }
            std::string new_name = tmpl + num + path.extension().string();
            if (new_name == path.filename().string()) continue;

            fs::path new_path = dir / new_name;
            std::error_code ec2;
            if (fs::exists(new_path, ec2)) new_path = unique_path(new_path);

            if (dry_run) {
                std::cout << "[DRY RUN] Would rename: " << path.filename().string()
                          << " -> " << new_name << "\n";
            } else {
                std::error_code rec;
                fs::rename(path, new_path, rec);
                if (rec) {
                    std::cerr << "Error renaming '" << path.filename().string()
                              << "': " << rec.message() << "\n";
                } else {
                    std::cout << path.filename().string()
                              << " -> " << new_name << "\n";
                    ++count;
                }
            }
        }
    }

    if (recursive) {
        std::vector<fs::path> subdirs;
        std::error_code iter_ec;
        fs::directory_iterator dit(dir, iter_ec);
        if (iter_ec) {
            std::cerr << "Permission denied accessing subdirectory in "
                      << dir.string() << "\n";
        } else {
            const fs::directory_iterator dend;
            while (dit != dend) {
                std::error_code dec;
                if (dit->is_directory(dec) && !dec) {
                    fs::path p = dit->path();
                    if (!should_skip(p)) subdirs.push_back(std::move(p));
                }
                dit.increment(iter_ec);
                if (iter_ec) {
                    std::cerr << "Permission denied accessing subdirectory in "
                              << dir.string() << "\n";
                    break;
                }
            }
        }
        for (const auto& sd : subdirs) {
            count += rename_by_template(tmpl, dry_run, recursive, sd, exe_name);
        }
    }

    return count;
}

// ---------- CLI ----------

static void print_help(const char* prog) {
    static const char* help_template = R"HELP(Usage: @PROG@ [OPTIONS]

Fast C++ rename utility for Termux / Linux.

Modes (exactly one is required):
  -r, --remove STRING
          Remove every occurrence of STRING from file and directory names.
  -s, --replace STR1 STR2
          Replace every occurrence of STR1 with STR2 in file and directory
          names.
  -t, --template NAME
          Rename regular files to NAME + a zero-padded sequence number,
          preserving each file's extension.

General options:
  -d, --dry-run
          Show what would be renamed without touching the filesystem.
  -R, --recursive
          Descend into subdirectories.
  -h, --help
          Show this help message and exit.

Examples:
  @PROG@ -r old_string
        Remove "old_string" from names in the current directory.

  @PROG@ --remove=-master --dry-run
        Remove "-master"; preview only (use --long=value for values that
        begin with a dash).

  @PROG@ -s old new --recursive
        Replace "old" with "new" recursively.

  @PROG@ -t photo_ --recursive
        Rename files recursively to photo_1, photo_2, ...

Behaviour notes:
  * Symlinks are skipped.
  * These directory names are skipped wherever they appear in a path:
      .cache .git .hg .idea .mypy_cache .nox .pytest_cache
      .ropeproject .ruff_cache .svn .tox .vscode __pycache__
  * If a target name already exists, a numeric suffix is appended:
      name.txt -> name_1.txt, name_2.txt, ...
  * Template mode renames only regular files. Subdirectories are
    recursed into when -R is given.
  * Template numbering padding scales with the number of files in each
    directory: 1 digit (<10), 2 digits (<100), 3 digits (<1000), else 4.
)HELP";

    std::string help = help_template;
    const std::string placeholder = "@PROG@";
    const std::string prog_str    = prog;
    std::size_t pos = 0;
    while ((pos = help.find(placeholder, pos)) != std::string::npos) {
        help.replace(pos, placeholder.size(), prog_str);
        pos += prog_str.size();
    }
    std::cout << help;
}

struct Args {
    std::string remove;
    std::string replace_from;
    std::string replace_to;
    std::string templ;
    bool has_remove   = false;
    bool has_replace  = false;
    bool has_template = false;
    bool dry_run      = false;
    bool recursive    = false;
};

static bool parse_args(int argc, char** argv, Args& a) {
    for (int i = 1; i < argc; ++i) {
        std::string_view s = argv[i];

        if (s == "-h" || s == "--help") {
            print_help(argv[0]);
            std::exit(0);
        } else if (s == "-d" || s == "--dry-run") {
            a.dry_run = true;
        } else if (s == "-R" || s == "--recursive") {
            a.recursive = true;
        } else if (s == "-r" || s == "--remove") {
            if (i + 1 >= argc) {
                std::cerr << "error: " << s << " requires an argument\n";
                return false;
            }
            a.remove = argv[++i];
            a.has_remove = true;
        } else if (starts_with(s, "--remove=")) {
            a.remove = std::string(s.substr(9));
            a.has_remove = true;
        } else if (s == "-s" || s == "--replace") {
            if (i + 2 >= argc) {
                std::cerr << "error: " << s << " requires two arguments\n";
                return false;
            }
            a.replace_from = argv[++i];
            a.replace_to   = argv[++i];
            a.has_replace  = true;
        } else if (s == "-t" || s == "--template") {
            if (i + 1 >= argc) {
                std::cerr << "error: " << s << " requires an argument\n";
                return false;
            }
            a.templ = argv[++i];
            a.has_template = true;
        } else if (starts_with(s, "--template=")) {
            a.templ = std::string(s.substr(11));
            a.has_template = true;
        } else {
            std::cerr << "error: unknown argument '" << s << "'\n";
            std::cerr << "Try '" << argv[0] << " --help' for usage.\n";
            return false;
        }
    }

    const int modes = static_cast<int>(a.has_remove)
                    + static_cast<int>(a.has_replace)
                    + static_cast<int>(a.has_template);
    if (modes != 1) {
        std::cerr << "error: exactly one of -r/--remove, -s/--replace, "
                     "-t/--template is required\n";
        std::cerr << "Try '" << argv[0] << " --help' for usage.\n";
        return false;
    }
    return true;
}

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);
    std::signal(SIGINT, on_sigint);

    Args args;
    if (!parse_args(argc, argv, args)) return 1;

    if (args.has_remove && args.remove.empty()) {
        std::cerr << "error: -r/--remove requires a non-empty string\n";
        return 1;
    }

    try {
        const fs::path cwd = fs::current_path();
        std::cout << "Working in directory: " << cwd.string() << "\n";
        if (args.recursive) std::cout << "Recursive mode enabled\n";
        if (args.dry_run)
            std::cout << "DRY RUN MODE - No actual changes will be made\n\n";

        const std::string exe_name =
            (argc > 0 && argv[0]) ? fs::path(argv[0]).filename().string() : "pnr";

        int count = 0;
        if (args.has_remove) {
            std::cout << "Removing '" << args.remove << "' from names...\n";
            count = rename_names(args.remove, "", args.dry_run,
                                 args.recursive, cwd);
        } else if (args.has_replace) {
            std::cout << "Replacing '" << args.replace_from << "' with '"
                      << args.replace_to << "' in names...\n";
            count = rename_names(args.replace_from, args.replace_to,
                                 args.dry_run, args.recursive, cwd);
        } else {
            std::cout << "Renaming files using template '"
                      << args.templ << "'...\n";
            count = rename_by_template(args.templ, args.dry_run,
                                       args.recursive, cwd, exe_name);
        }
        std::cout << "\nOperation completed. " << count
                  << " items processed.\n";
    } catch (const std::exception& e) {
        std::cerr << "An error occurred: " << e.what() << "\n";
        return 1;
    }
    return 0;
}