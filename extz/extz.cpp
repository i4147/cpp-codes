// extinfo.cpp - report file extensions in the current directory, recursively.
// C++17, single pass, no external dependencies. Built for Termux (clang/libc++).

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include <sys/ioctl.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

constexpr const char* kVersion = "2.0.0";

namespace color {
constexpr const char* reset  = "\033[0m";
constexpr const char* dim    = "\033[2m";
constexpr const char* gray   = "\033[90m";
constexpr const char* header = "\033[1m\033[36m";
constexpr const char* ext    = "\033[1m\033[35m";
constexpr const char* count  = "\033[1m\033[32m";
constexpr const char* data   = "\033[33m";
}  // namespace color

constexpr const char* kHelp = R"HELP(extinfo v2.0.0 - per-extension file statistics for Termux

USAGE
  extinfo [options]

DESCRIPTION
  Walks the current directory recursively and groups every regular file by
  extension. For each extension it prints the file count and the total size.
  Files without an extension are grouped under <no-ext>. Directories listed
  in the skip rules (.git, node_modules, __pycache__, .venv, .gradle, .cache)
  are not entered at all.

OPTIONS
  -s, --sort KEY    Sort rows by KEY: count (default), size, or name.
  -t, --top N       Show only the first N rows. Totals still cover everything.
      --no-size     Count files without reading sizes (faster; sizes show "-").
      --no-color    Disable ANSI colors. Colors are also off when piped.
  -h, --help        Show this help and exit.
  -V, --version     Show the version and exit.

EXAMPLES
  extinfo
      Full report for the current directory, sorted by file count.

  extinfo --sort size --top 10
      The ten extensions that use the most space.

  extinfo -s name --no-color > report.txt
      Alphabetical plain-text report saved to a file.

  cd ~/storage/downloads && extinfo -t 5
      The five most common extensions in your Android downloads folder.

  extinfo --no-size
      Count-only scan. Fastest mode for very large trees.

EXTRA HELP
  Storage access: run "termux-setup-storage" once so ~/storage/... is readable.
  Speed: scanning ~/storage is slower than $HOME because of the Android storage
  layer. Use --no-size to skip the per-file size lookup.
  Option values can be written as --top=5 or --top 5.
  Exit codes: 0 success, 1 runtime error, 2 invalid usage.
)HELP";

enum class SortKey { Count, Size, Name };

struct Options {
    bool use_color = true;
    bool show_size = true;
    bool help = false;
    bool version = false;
    SortKey sort = SortKey::Count;
    std::size_t top = 0;  // 0 means show all rows
};

struct ExtStats {
    std::uint64_t count = 0;
    std::uint64_t bytes = 0;
};

struct Row {
    std::string ext;
    std::uint64_t count;
    std::uint64_t bytes;
};

using ExtMap = std::unordered_map<std::string, ExtStats>;

// Placeholder for dh.should_skip. Replace these rules with a port of dh.py.
bool is_skipped_dir(const fs::path& p) {
    static const char* const kSkip[] = {".git", "node_modules", "__pycache__", ".venv", ".gradle", ".cache"};
    const std::string name = p.filename().string();
    for (const char* s : kSkip) {
        if (name == s) return true;
    }
    return false;
}

std::string extension_of(const std::string& name) {
    const auto dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 == name.size()) {
        return "<no-ext>";
    }
    return name.substr(dot);
}

ExtMap scan(bool show_size) {
    ExtMap map;
    map.reserve(256);

    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    if (ec) throw std::runtime_error("cannot read current directory: " + ec.message());

    fs::recursive_directory_iterator it(cwd, fs::directory_options::skip_permission_denied, ec);
    if (ec) throw std::runtime_error("cannot open directory: " + ec.message());

    const fs::recursive_directory_iterator end;
    while (it != end) {
        const fs::directory_entry& entry = *it;
        std::error_code e;

        if (entry.is_directory(e)) {
            if (is_skipped_dir(entry.path())) it.disable_recursion_pending();
        } else if (entry.is_regular_file(e)) {
            ExtStats& st = map[extension_of(entry.path().filename().string())];
            ++st.count;
            if (show_size) {
                std::error_code se;
                const auto sz = entry.file_size(se);
                if (!se) st.bytes += sz;
            }
        }

        std::error_code ie;
        it.increment(ie);
        if (ie) break;
    }
    return map;
}

std::vector<Row> build_rows(const ExtMap& map, SortKey key) {
    std::vector<Row> rows;
    rows.reserve(map.size());
    for (const auto& [ext, st] : map) {
        rows.push_back({ext, st.count, st.bytes});
    }
    std::sort(rows.begin(), rows.end(), [key](const Row& a, const Row& b) {
        switch (key) {
            case SortKey::Count:
                if (a.count != b.count) return a.count > b.count;
                break;
            case SortKey::Size:
                if (a.bytes != b.bytes) return a.bytes > b.bytes;
                break;
            case SortKey::Name:
                return a.ext < b.ext;
        }
        return a.ext < b.ext;
    });
    return rows;
}

std::string format_size(std::uint64_t bytes) {
    static const char* const kUnits[] = {"B", "KB", "MB", "GB", "TB", "PB"};
    double v = static_cast<double>(bytes);
    int i = 0;
    while (v >= 1024.0 && i < 5) {
        v /= 1024.0;
        ++i;
    }
    char buf[48];
    if (i == 0) {
        std::snprintf(buf, sizeof buf, "%llu B", static_cast<unsigned long long>(bytes));
    } else {
        std::snprintf(buf, sizeof buf, "%.1f %s", v, kUnits[i]);
    }
    return buf;
}

std::size_t terminal_width() {
    winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        return ws.ws_col;
    }
    return 80;
}

// Appends one padded cell. Padding is computed from the visible text length,
// so ANSI escape sequences do not disturb column alignment.
void append_cell(std::string& out, const std::string& text, std::size_t width,
                 bool right_align, const char* style, bool use_color) {
    const std::size_t pad = text.size() < width ? width - text.size() : 0;
    if (right_align) out.append(pad, ' ');
    if (use_color && style) out += style;
    out += text;
    if (use_color && style) out += color::reset;
    if (!right_align) out.append(pad, ' ');
}

std::string render_report(const std::vector<Row>& rows, const Options& opt) {
    const std::size_t term = terminal_width();
    const std::size_t col1 = std::max<std::size_t>(10, static_cast<std::size_t>(term * 0.15));
    const std::size_t col2 = 12;
    const std::size_t col3 = std::max<std::size_t>(16, term - col1 - col2 - 5);
    const std::size_t sep_len = col1 + col2 + col3 + 6;

    std::string out;
    out.reserve(4096 + rows.size() * (col1 + col2 + col3 + 8));

    // Header and separator
    append_cell(out, "Extension", col1, false, color::header, opt.use_color);
    out += " | ";
    append_cell(out, "Count", col2, true, color::header, opt.use_color);
    out += " | ";
    append_cell(out, "Total Size", col3, false, color::header, opt.use_color);
    out += '\n';
    if (opt.use_color) out += color::dim;
    out.append(sep_len, '-');
    if (opt.use_color) out += color::reset;
    out += '\n';

    const std::size_t shown = (opt.top != 0 && opt.top < rows.size()) ? opt.top : rows.size();
    std::uint64_t total_files = 0;
    std::uint64_t total_bytes = 0;
    for (const Row& r : rows) {
        total_files += r.count;
        total_bytes += r.bytes;
    }

    for (std::size_t i = 0; i < shown; ++i) {
        const Row& r = rows[i];
        std::string size_text = opt.show_size ? format_size(r.bytes) : "-";
        if (size_text.size() > col3) size_text = size_text.substr(0, col3 - 3) + "...";

        append_cell(out, r.ext, col1, false, color::ext, opt.use_color);
        out += " | ";
        append_cell(out, std::to_string(r.count), col2, true, color::count, opt.use_color);
        out += " | ";
        append_cell(out, size_text, col3, false, color::data, opt.use_color);
        out += '\n';
    }

    // Summary (totals cover all rows, even when --top hides some)
    const std::string lines[] = {
        "\u2713 Total unique extensions: " + std::to_string(rows.size()),
        "\u2713 Total files: " + std::to_string(total_files),
        "\u2713 Total size: " + (opt.show_size ? format_size(total_bytes) : std::string("-")),
    };
    out += '\n';
    for (const auto& line : lines) {
        if (opt.use_color) out += color::gray;
        out += line;
        if (opt.use_color) out += color::reset;
        out += '\n';
    }
    return out;
}

Options parse_args(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        std::optional<std::string> inline_value;

        if (arg.rfind("--", 0) == 0) {
            const auto eq = arg.find('=');
            if (eq != std::string::npos) {
                inline_value = arg.substr(eq + 1);
                arg = arg.substr(0, eq);
            }
        }

        auto value = [&]() -> std::string {
            if (inline_value) return *inline_value;
            if (i + 1 >= argc) throw std::invalid_argument("option " + arg + " requires a value");
            return argv[++i];
        };

        if (arg == "-h" || arg == "--help") {
            o.help = true;
        } else if (arg == "-V" || arg == "--version") {
            o.version = true;
        } else if (arg == "--no-color") {
            o.use_color = false;
        } else if (arg == "--no-size") {
            o.show_size = false;
        } else if (arg == "-s" || arg == "--sort") {
            const std::string v = value();
            if (v == "count") o.sort = SortKey::Count;
            else if (v == "size") o.sort = SortKey::Size;
            else if (v == "name") o.sort = SortKey::Name;
            else throw std::invalid_argument("--sort expects count, size, or name, got '" + v + "'");
        } else if (arg == "-t" || arg == "--top") {
            const std::string v = value();
            try {
                o.top = std::stoul(v);
            } catch (...) {
                throw std::invalid_argument("--top expects a non-negative integer, got '" + v + "'");
            }
        } else {
            throw std::invalid_argument("unknown option: " + arg);
        }
    }
    return o;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    try {
        opt = parse_args(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "extinfo: %s\nTry 'extinfo --help' for usage.\n", e.what());
        return 2;
    }

    if (opt.help) {
        std::fputs(kHelp, stdout);
        return 0;
    }
    if (opt.version) {
        std::printf("extinfo %s\n", kVersion);
        return 0;
    }

    opt.use_color = opt.use_color && isatty(STDOUT_FILENO);

    try {
        const ExtMap map = scan(opt.show_size);
        if (map.empty()) {
            std::puts("No files found.");
            return 0;
        }
        const std::vector<Row> rows = build_rows(map, opt.sort);
        const std::string report = render_report(rows, opt);
        std::fwrite(report.data(), 1, report.size(), stdout);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "Error: %s\n", e.what());
        return 1;
    }
    return 0;
}
