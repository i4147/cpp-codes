i eant a script that does job of these 3 scripts:
1. remove broken syml8nks
2.create dymlink for my scripts in 3 dirs (~/bin  ~/bashbin   ~/.local/bin)
3. fix shebang of .py .sh .zsh files in 3 dirs mentioned.
4. make files fix shebang in 3 dirs executable
5. report stats: vhanged, removed,modified (just fname is enough,not full path)

# File: blink/blink.cpp
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);

    bool dry_run = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-d") == 0) {
            dry_run = true;
            break;
        }
    }

    std::error_code ec;
    const fs::path root = fs::current_path(ec);
    if (ec) {
        std::cerr << "blink: cannot get current directory: " << ec.message() << '\n';
        return 1;
    }

    fs::recursive_directory_iterator it(
        root, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        std::cerr << "blink: cannot open directory: " << ec.message() << '\n';
        return 1;
    }

    std::string out;
    out.reserve(4096);

    const fs::recursive_directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }

        const fs::directory_entry& entry = *it;
        const fs::path& p = entry.path();

        if (p.filename() == ".git") {
            if (entry.is_directory(ec)) {
                it.disable_recursion_pending();
            }
            ec.clear();
            continue;
        }

        if (!entry.is_symlink(ec)) {
            ec.clear();
            continue;
        }
        ec.clear();

        // exists() follows the link, so false means the target is missing (broken link)
        if (fs::exists(p, ec)) {
            ec.clear();
            continue;
        }
        ec.clear();

        const std::string name = p.filename().string();
        if (dry_run) {
            out += " - ";
            out += name;
            out += " (rerun without -d to remove)\n";
        } else {
            fs::remove(p, ec);
            if (!ec) {
                out += " - ";
                out += name;
                out += " removed.\n";
            } else {
                std::cerr << "blink: failed to remove " << name << ": " << ec.message() << '\n';
                ec.clear();
            }
        }
    }

    std::cout << out;
    return 0;
}
# File: csym/csim.cpp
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
# File: fixshebang/fixshebang.cpp
// binlink - symlink extensionless scripts and audit/fix shebangs (Termux)
// Build: ./build.sh

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr const char* kVersion = "1.1.0";
constexpr std::uintmax_t kMaxScanBytes = 16ULL * 1024 * 1024;

struct Rule {
    std::string_view ext;
    std::string_view shebang;
};

constexpr Rule kRules[] = {
    {"py",  "#!/data/data/com.termux/files/usr/bin/env python"},
    {"sh",  "#!/data/data/com.termux/files/usr/bin/bash"},
    {"zsh", "#!/data/data/com.termux/files/usr/bin/zsh"},
};

struct LinkJob {
    std::string_view subdir;
    std::string_view ext;
};

constexpr LinkJob kLinkJobs[] = {
    {"bashbin",    "zsh"},
    {"bin",        "py"},
    {".local/bin", "py"},
};

constexpr std::string_view kAuditDirs[] = {"bashbin", "bin", ".local/bin"};

struct Options {
    bool dry_run = false;
    bool verbose = false;
    bool do_links = true;
    bool do_check = true;
    bool fix = true;
};

struct Stats {
    std::size_t created = 0;
    std::size_t replaced = 0;
    std::size_t skipped = 0;
    std::size_t link_errors = 0;
    std::size_t checked = 0;
    std::size_t problems = 0;
    std::size_t fixed = 0;
};

void print_help() {
    std::cout << R"HELP(binlink v1.1.0 - symlink extensionless scripts and audit/fix shebangs (Termux)

USAGE
  binlink [OPTIONS]

WHAT IT DOES
  1. Links:  for every *.zsh in ~/bashbin and *.py in ~/bin and ~/.local/bin,
             creates an extensionless symlink next to the real file
             (e.g. ~/bin/backup.py -> ~/bin/backup).
  2. Audit:  checks line 1 of every *.py, *.sh and *.zsh file in those three
             directories against the required Termux shebang. It also reports
             files with no shebang or more than one shebang line.
   3. -f, --fix:  Fix shebang problems (default; kept for compatibility)
    --no-fix      Report shebang problems without changing files


OPTIONS
  -n, --dry-run     Show what would change without touching any file
  -f, --fix         Fix shebang problems in place (needs the audit step)
  -v, --verbose     Also print skipped entries and missing directories
      --check-only  Run only the shebang audit (no links)
      --no-check    Run only the symlink step (no shebang audit)
  -h, --help        Show this help and exit
      --version     Show version and exit

REQUIRED SHEBANGS
  .py   #!/data/data/com.termux/files/usr/bin/env python
  .sh   #!/data/data/com.termux/files/usr/bin/bash
  .zsh  #!/data/data/com.termux/files/usr/bin/zsh

EXAMPLES
  binlink                       Create missing links, then audit shebangs
  binlink --check-only          Only report shebang problems
  binlink --check-only --fix    Report and fix shebang problems
  binlink -n -f                 Preview shebang fixes without writing
  binlink -v --no-check         Verbose link run, skip the audit
  binlink -f && echo clean      Exit code 0 means no problems remain

EXTRA HELP
  Exit codes: 0 all clean, 1 link errors or unfixed shebang problems,
              2 bad usage.

  Link behaviour: an existing regular file with the link name is replaced by
  the symlink, valid symlinks are left alone, dangling symlinks are replaced,
  and directories are never touched.

  Audit behaviour: hidden files and files larger than 16 MiB are skipped.
  Any line starting with "#!" counts as a shebang, so a later "#!" line is
  reported as MULTIPLE. --fix removes those extra lines, which can affect
  "#!" text inside heredocs or strings. Check the diff or keep a backup
  (git, or cp) before fixing a large batch.

  Make sure the link directories are in PATH:
    export PATH="$HOME/bin:$HOME/.local/bin:$PATH"

  Fix one script by hand:
    sed -i '1s|.*|#!/data/data/com.termux/files/usr/bin/bash|' file.sh
)HELP";
}

fs::path home_dir() {
    const char* h = std::getenv("HOME");
    if (h && *h) return fs::path(h);
    return fs::path("/data/data/com.termux/files/home");
}

bool is_hidden(const fs::path& p) {
    const std::string name = p.filename().string();
    return !name.empty() && name.front() == '.';
}

bool has_ext(const fs::path& p, std::string_view ext) {
    const std::string e = p.extension().string();
    return e.size() == ext.size() + 1 && e[0] == '.' &&
           std::string_view(e).substr(1) == ext;
}

const Rule* rule_for(const fs::path& p) {
    for (const Rule& r : kRules)
        if (has_ext(p, r.ext)) return &r;
    return nullptr;
}

std::string_view rtrim(std::string_view s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t'))
        s.remove_suffix(1);
    return s;
}

bool is_shebang_line(std::string_view s) {
    return s.size() >= 2 && s[0] == '#' && s[1] == '!';
}

std::vector<fs::path> collect(const fs::path& dir, std::string_view ext, bool any_rule) {
    std::vector<fs::path> out;
    std::error_code ec;
    fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
    for (; !ec && it != end; it.increment(ec)) {
        const fs::path& p = it->path();
        if (is_hidden(p)) continue;
        if (any_rule ? (rule_for(p) == nullptr) : !has_ext(p, ext)) continue;
        std::error_code fec;
        if (fs::is_regular_file(p, fec)) out.push_back(p);
    }
    return out;
}

void link_one(const fs::path& src, const Options& opt, Stats& st) {
    std::error_code ec;
    const fs::path real = fs::canonical(src, ec);
    if (ec) {
        ++st.link_errors;
        std::cerr << "binlink: cannot resolve " << src.string() << ": " << ec.message() << '\n';
        return;
    }
    const fs::path link = real.parent_path() / real.stem();
    const fs::path target = real.filename();

    ec.clear();
    const fs::file_type type = fs::symlink_status(link, ec).type();
    ec.clear();

    bool replacing = false;
    switch (type) {
        case fs::file_type::not_found:
            break;
        case fs::file_type::symlink:
            if (fs::exists(link, ec)) {
                ++st.skipped;
                if (opt.verbose) std::cout << "Skipped: " << link.string() << " (already linked)\n";
                return;
            }
            ec.clear();
            replacing = true;
            break;
        case fs::file_type::directory:
            ++st.link_errors;
            std::cerr << "binlink: refusing to replace directory " << link.string() << '\n';
            return;
        default:
            replacing = true;
            break;
    }

    if (opt.dry_run) {
        std::cout << "Would " << (replacing ? "replace" : "create") << ": "
                  << link.string() << " -> " << target.string() << '\n';
    } else {
        if (replacing) {
            fs::remove(link, ec);
            if (ec) {
                ++st.link_errors;
                std::cerr << "binlink: cannot remove " << link.string() << ": " << ec.message() << '\n';
                return;
            }
        }
        fs::create_symlink(target, link, ec);
        if (ec) {
            ++st.link_errors;
            std::cerr << "binlink: cannot link " << link.string() << ": " << ec.message() << '\n';
            return;
        }
        std::cout << (replacing ? "Replaced: " : "Created: ")
                  << link.string() << " -> " << target.string() << '\n';
    }

    if (replacing) ++st.replaced;
    else ++st.created;
}

void process_links(const fs::path& home, const Options& opt, Stats& st) {
    for (const LinkJob& job : kLinkJobs) {
        const fs::path dir = home / std::string(job.subdir);
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) {
            if (opt.verbose) std::cout << "Skip (missing): " << dir.string() << '\n';
            continue;
        }
        for (const fs::path& f : collect(dir, job.ext, false))
            link_one(f, opt, st);
    }
}

// Rewrites the file so line 1 is the expected shebang and no other shebang lines remain.
// Every other line is copied byte-for-byte.
bool write_fixed(const fs::path& file, std::string_view data, std::string_view expected) {
    std::string out;
    out.reserve(data.size() + expected.size() + 1);
    out.append(expected);
    out.push_back('\n');

    std::size_t start = 0;
    while (start < data.size()) {
        const std::size_t nl = data.find('\n', start);
        const std::size_t end = nl == std::string_view::npos ? data.size() : nl;
        const std::string_view raw = data.substr(start, end - start);
        if (!is_shebang_line(rtrim(raw))) {
            out.append(raw);
            if (nl != std::string_view::npos) out.push_back('\n');
        }
        if (nl == std::string_view::npos) break;
        start = nl + 1;
    }

    std::ofstream outf(file, std::ios::binary | std::ios::trunc);
    if (!outf) return false;
    outf.write(out.data(), static_cast<std::streamsize>(out.size()));
    return static_cast<bool>(outf);
}

void check_file(const fs::path& file, std::string_view expected, const Options& opt, Stats& st) {
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(file, ec);
    if (ec) {
        ++st.problems;
        std::cerr << "binlink: cannot stat " << file.string() << ": " << ec.message() << '\n';
        return;
    }
    if (size > kMaxScanBytes) {
        std::cerr << "binlink: skipped (over 16 MiB): " << file.string() << '\n';
        return;
    }

    std::ifstream in(file, std::ios::binary);
    if (!in) {
        ++st.problems;
        std::cerr << "binlink: cannot open " << file.string() << '\n';
        return;
    }
    const std::size_t want = static_cast<std::size_t>(size);
    std::string data(want, '\0');
    in.read(data.data(), static_cast<std::streamsize>(want));
    data.resize(static_cast<std::size_t>(in.gcount()));

    const std::string_view view(data);
    std::vector<std::size_t> shebang_lines;
    std::string first_line;
    std::size_t line_no = 0, start = 0;
    while (start < view.size()) {
        const std::size_t nl = view.find('\n', start);
        const std::size_t end = nl == std::string_view::npos ? view.size() : nl;
        const std::string_view trimmed = rtrim(view.substr(start, end - start));
        ++line_no;
        if (line_no == 1) first_line = std::string(trimmed);
        if (is_shebang_line(trimmed)) shebang_lines.push_back(line_no);
        if (nl == std::string_view::npos) break;
        start = nl + 1;
    }

    ++st.checked;
    const bool first_ok = !shebang_lines.empty() && shebang_lines.front() == 1;
    const bool wrong_first = !first_ok || first_line != expected;
    const bool multiple = shebang_lines.size() > 1;
    if (!wrong_first && !multiple) return;

    std::cout << (first_ok ? "[MISMATCH] " : "[MISSING]  ") << file.string() << '\n';
    if (!first_ok) {
        std::cout << "    line 1 has no shebang\n";
    } else if (first_line != expected) {
        std::cout << "    found    '" << first_line << "'\n";
    }
    std::cout << "    expected '" << expected << "'\n";
    if (multiple) {
        std::cout << "    [MULTIPLE] " << shebang_lines.size() << " shebang lines at lines ";
        for (std::size_t i = 0; i < shebang_lines.size(); ++i) {
            if (i) std::cout << ", ";
            std::cout << shebang_lines[i];
        }
        std::cout << '\n';
    }

    if (!opt.fix) {
        ++st.problems;
        return;
    }
    if (opt.dry_run) {
        std::cout << "    -> would fix (dry run)\n";
        ++st.problems;
        return;
    }
    if (!write_fixed(file, view, expected)) {
        ++st.problems;
        std::cerr << "binlink: cannot write " << file.string() << '\n';
        return;
    }
    ++st.fixed;
    std::cout << "    -> fixed\n";
}

void audit(const fs::path& home, const Options& opt, Stats& st) {
    for (std::string_view sub : kAuditDirs) {
        const fs::path dir = home / std::string(sub);
        std::error_code ec;
        if (!fs::is_directory(dir, ec)) {
            if (opt.verbose) std::cout << "Skip (missing): " << dir.string() << '\n';
            continue;
        }
        for (const fs::path& f : collect(dir, {}, true)) {
            if (const Rule* r = rule_for(f))
                check_file(f, r->shebang, opt, st);
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);

    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        if (a == "-h" || a == "--help") {
            print_help();
            return 0;
        } else if (a == "--version") {
            std::cout << "binlink " << kVersion << '\n';
            return 0;
        } else if (a == "-n" || a == "--dry-run") {
            opt.dry_run = true;
        } else if (a == "-f" || a == "--fix") {
            opt.fix = true;                 // still accepted, now redundant
        } else if (a == "--no-fix" || a == "--report-only") {
            opt.fix = false;                // audit and report only
        } else if (a == "-v" || a == "--verbose") {
            opt.verbose = true;
        } else if (a == "--check-only") {
            opt.do_links = false;
        } else if (a == "--no-check") {
            opt.do_check = false;
        } else {
            std::cerr << "binlink: unknown option '" << a << "'\n"
                      << "Try 'binlink --help' for more information.\n";
            return 2;
        }
    }

    if (!opt.do_links && !opt.do_check) {
        std::cerr << "binlink: nothing to do (--check-only and --no-check together)\n";
        return 2;
    }


    const fs::path home = home_dir();
    Stats st;

    if (opt.do_links) process_links(home, opt, st);
    if (opt.do_check) audit(home, opt, st);

    if (opt.dry_run) std::cout << "\n(dry run: nothing was written)\n";
    if (opt.do_links) {
        std::cout << "\nLinks:   created " << st.created << ", replaced " << st.replaced
                  << ", skipped " << st.skipped << ", errors " << st.link_errors << '\n';
    }
    if (opt.do_check) {
        std::cout << "Shebang: checked " << st.checked << ", problems " << st.problems
                  << ", fixed " << st.fixed << '\n';
    }

    return (st.link_errors || st.problems) ? 1 : 0;
}
