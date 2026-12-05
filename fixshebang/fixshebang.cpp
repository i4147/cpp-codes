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
