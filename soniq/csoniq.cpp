// sort_uniq.cpp - sort and de-duplicate lines inside a line range (Termux-optimized)
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr const char* kVersion = "1.0.0";
constexpr std::size_t kBinaryProbe = 8192;
constexpr std::size_t kMaxDupShown = 50;
constexpr std::string_view kWs = " \t\r\n\v\f";

void print_help(const char* prog) {
    std::cout << "sort_uniq - sort and remove duplicate lines inside a line range of a text file\n\n"
              << "USAGE\n"
              << "  " << prog << " <file> [start_line end_line]\n"
              << "  " << prog << " <file>              (you will be asked for the range)\n"
              << "  " << prog << " -h | --help\n"
              << "  " << prog << " -v | --version\n\n"
              << "ARGUMENTS\n"
              << "  file         Text file to process. Binary files are skipped.\n"
              << "  start_line   First line to process (1-based, inclusive).\n"
              << "  end_line     Last line to process (1-based, inclusive), must be >= start_line.\n\n"
              << "  If start_line or end_line is missing or invalid, you will be asked to enter it.\n\n"
              << "BEHAVIOUR\n"
              << "  - Lines in the range are trimmed of surrounding whitespace.\n"
              << "  - Blank lines in the range are dropped.\n"
              << "  - The remaining lines are sorted (UTF-8 byte order) and duplicates are removed.\n"
              << "  - Lines outside the range are kept exactly as they are.\n"
              << "  - The file is only rewritten when something actually changes.\n"
              << "  - Writing is atomic: a temp file is written, then renamed over the original.\n\n"
              << "OPTIONS\n"
              << "  -h, --help       Show this help and exit.\n"
              << "  -v, --version    Show version and exit.\n\n"
              << "EXAMPLES\n"
              << "  # Sort and de-duplicate lines 1 to 500 of words.txt\n"
              << "  " << prog << " words.txt 1 500\n\n"
              << "  # Process the whole file (find the line count first)\n"
              << "  wc -l words.txt\n"
              << "  " << prog << " words.txt 1 <line_count>\n\n"
              << "  # Interactive mode: the program asks for the range\n"
              << "  " << prog << " words.txt\n\n"
              << "  # Only lines 20 to 20000 of a large list\n"
              << "  " << prog << " big.txt 20 20000\n\n"
              << "EXIT STATUS\n"
              << "  0  success (or binary file skipped)\n"
              << "  1  error (missing file, bad arguments, I/O failure)\n\n"
              << "TIPS (Termux)\n"
              << "  - Keep a backup of important files first: cp file file.bak\n"
              << "  - Work from Termux home (~/) rather than /sdcard for better speed.\n";
}

[[noreturn]] void die(const std::string& msg, int code = 1) {
    std::cerr << "Error: " << msg << '\n';
    std::exit(code);
}

std::string_view trim(std::string_view s) {
    auto b = s.find_first_not_of(kWs);
    if (b == std::string_view::npos) return {};
    auto e = s.find_last_not_of(kWs);
    return s.substr(b, e - b + 1);
}

std::optional<long long> parse_int(std::string_view sv) {
    std::string s(trim(sv));
    if (s.empty()) return std::nullopt;
    char* end = nullptr;
    errno = 0;
    long long v = std::strtoll(s.c_str(), &end, 10);
    if (errno != 0 || end == s.c_str() || *end != '\0') return std::nullopt;
    return v;
}

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) die("cannot open file: " + path);
    in.seekg(0, std::ios::end);
    std::streamoff sz = in.tellg();
    if (sz < 0) die("cannot determine file size: " + path);
    in.seekg(0, std::ios::beg);
    std::string data(static_cast<std::size_t>(sz), '\0');
    in.read(data.data(), sz);
    data.resize(static_cast<std::size_t>(in.gcount()));
    return data;
}

bool is_binary(std::string_view data) {
    auto probe = data.substr(0, std::min(kBinaryProbe, data.size()));
    return probe.find('\0') != std::string_view::npos;
}

// Mirrors Python's str.splitlines() for \n and \r\n endings.
std::vector<std::string_view> split_lines(std::string_view data) {
    std::vector<std::string_view> lines;
    lines.reserve(data.size() / 32 + 1);
    std::size_t pos = 0;
    while (pos < data.size()) {
        std::size_t nl = data.find('\n', pos);
        std::size_t end = (nl == std::string_view::npos) ? data.size() : nl;
        std::size_t line_end = end;
        if (line_end > pos && data[line_end - 1] == '\r') --line_end;
        lines.emplace_back(data.data() + pos, line_end - pos);
        if (nl == std::string_view::npos) break;
        pos = nl + 1;
    }
    return lines;
}

void atomic_write(const std::string& path, const std::string& content) {
    const std::string tmp = path + ".sortuniq.tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) die("cannot create temp file: " + tmp);
    bool ok = std::fwrite(content.data(), 1, content.size(), f) == content.size();
    ok = ok && std::fflush(f) == 0;
    ok = (std::fclose(f) == 0) && ok;
    if (!ok) {
        std::remove(tmp.c_str());
        die("failed to write temp file (disk full?)");
    }
    if (std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        die("cannot replace original file: " + path);
    }
}

// Asks until a valid integer in [lo, hi] is obtained. A value passed on the
// command line is used if valid; otherwise the user is prompted.
long long get_line_number(const std::optional<std::string>& arg, const char* label,
                          long long lo, long long hi) {
    if (arg) {
        auto v = parse_int(*arg);
        if (!v) {
            std::cout << "  " << label << " must be an integer.\n";
        } else if (*v < lo || *v > hi) {
            std::cout << "  " << label << " must be between " << lo << " and " << hi << ".\n";
        } else {
            return *v;
        }
    }
    while (true) {
        std::cout << label << " (" << lo << "-" << hi << "): " << std::flush;
        std::string line;
        if (!std::getline(std::cin, line)) die("no input received");
        auto v = parse_int(line);
        if (v && *v >= lo && *v <= hi) return *v;
        std::cout << "  Please enter an integer between " << lo << " and " << hi << ".\n";
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);

    std::vector<std::string> pos;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            print_help(argv[0]);
            return 0;
        }
        if (a == "-v" || a == "--version") {
            std::cout << "sort_uniq " << kVersion << '\n';
            return 0;
        }
        if (a == "--") {
            for (++i; i < argc; ++i) pos.emplace_back(argv[i]);
            break;
        }
        if (a.size() > 1 && a[0] == '-') die("unknown option '" + a + "' (see --help)");
        pos.push_back(a);
    }

    if (pos.empty()) {
        std::cerr << "Usage: " << argv[0] << " <file> [start_line end_line]\n"
                  << "Run with --help for examples.\n";
        return 1;
    }
    if (pos.size() > 3) die("too many arguments (see --help)");

    const std::string file = pos[0];
    std::optional<std::string> arg_start, arg_end;
    if (pos.size() >= 2) arg_start = pos[1];
    if (pos.size() >= 3) arg_end = pos[2];

    struct stat st {};
    if (stat(file.c_str(), &st) != 0) die("file not found: " + file);
    if (S_ISDIR(st.st_mode)) die(file + " is a directory, not a file");

    const std::string data = read_file(file);
    if (is_binary(data)) {
        std::cout << "Skipping binary file: " << file << '\n';
        return 0;
    }

    const auto lines = split_lines(data);
    const long long total = static_cast<long long>(lines.size());
    if (total == 0) {
        std::cout << "File is empty, nothing to do.\n";
        return 0;
    }

    const long long start = get_line_number(arg_start, "Start line", 1, total);
    const long long end = get_line_number(arg_end, "End line", start, total);

    const auto s = static_cast<std::size_t>(start - 1);
    const auto e = static_cast<std::size_t>(end);  // exclusive

    // Collect non-blank, trimmed lines in the range, in original order.
    std::vector<std::string_view> ordered;
    ordered.reserve(e - s);
    for (std::size_t i = s; i < e; ++i) {
        auto t = trim(lines[i]);
        if (!t.empty()) ordered.push_back(t);
    }
    const std::size_t blanks = (e - s) - ordered.size();

    std::vector<std::string_view> sorted_all = ordered;
    std::sort(sorted_all.begin(), sorted_all.end());

    std::vector<std::string_view> unique;
    std::vector<std::string_view> dups;
    unique.reserve(sorted_all.size());
    for (std::size_t i = 0; i < sorted_all.size(); ++i) {
        if (i > 0 && sorted_all[i] == sorted_all[i - 1]) {
            if (dups.empty() || dups.back() != sorted_all[i]) dups.push_back(sorted_all[i]);
        } else {
            unique.push_back(sorted_all[i]);
        }
    }
    const std::size_t removed = ordered.size() - unique.size();
    const bool changed = blanks > 0 || removed > 0 || !std::is_sorted(ordered.begin(), ordered.end());

    if (changed) {
        std::string out;
        out.reserve(data.size() + 1);
        for (std::size_t i = 0; i < s; ++i) { out.append(lines[i]); out.push_back('\n'); }
        for (auto u : unique)               { out.append(u);         out.push_back('\n'); }
        for (std::size_t i = e; i < lines.size(); ++i) { out.append(lines[i]); out.push_back('\n'); }
        atomic_write(file, out);
    }

    const std::string range_str = " in lines " + std::to_string(start) + "-" + std::to_string(end);

    if (removed > 0) {
        std::cout << "\n✓ " << removed << " duplicate" << (removed != 1 ? "s" : "")
                  << " removed" << range_str << " and file sorted\n";
    } else if (changed) {
        std::cout << "✓ File region sorted (all lines were unique)" << range_str << '\n';
    } else {
        std::cout << "✓ Region already sorted and unique, file left untouched" << range_str << '\n';
    }
    if (blanks > 0) {
        std::cout << "  (" << blanks << " blank line" << (blanks != 1 ? "s" : "") << " dropped)\n";
    }

    if (!dups.empty()) {
        std::cout << "\nDuplicate lines removed:\n";
        const std::size_t shown = std::min(dups.size(), kMaxDupShown);
        for (std::size_t i = 0; i < shown; ++i) std::cout << "  " << dups[i] << '\n';
        if (dups.size() > kMaxDupShown) {
            std::cout << "... (" << (dups.size() - kMaxDupShown) << " more duplicate lines not shown)\n";
        }
    }
    return 0;
}
