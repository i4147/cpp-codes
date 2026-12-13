// pip_search.cpp
// Build (Termux):  clang++ -O2 -std=c++17 -o pip_search pip_search.cpp
// Static build:    clang++ -O2 -std=c++17 -static -o pip_search pip_search.cpp

#include <algorithm>
#include <cctype>
#include <clocale>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <queue>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr const char* kDefaultPath = "/sdcard/data/pip.json";
constexpr int kDefaultLimit = 20;

// ---------------------------------------------------------------------------
// JSON primitives
// ---------------------------------------------------------------------------

inline void skip_ws(const char*& p, const char* end) {
    while (p < end) {
        char c = *p;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++p;
        else break;
    }
}

bool parse_string(const char*& p, const char* end, std::string& out) {
    if (p >= end || *p != '"') return false;
    ++p;
    out.clear();
    while (p < end) {
        char c = *p++;
        if (c == '"') return true;
        if (c != '\\') { out.push_back(c); continue; }
        if (p >= end) return false;
        switch (*p++) {
            case '"':  out.push_back('"');  break;
            case '\\': out.push_back('\\'); break;
            case '/':  out.push_back('/');  break;
            case 'b':  out.push_back('\b'); break;
            case 'f':  out.push_back('\f'); break;
            case 'n':  out.push_back('\n'); break;
            case 'r':  out.push_back('\r'); break;
            case 't':  out.push_back('\t'); break;
            case 'u': {
                if (p + 4 > end) return false;
                unsigned cp = 0;
                for (int i = 0; i < 4; ++i) {
                    char h = p[i];
                    unsigned v;
                    if      (h >= '0' && h <= '9') v = h - '0';
                    else if (h >= 'a' && h <= 'f') v = h - 'a' + 10;
                    else if (h >= 'A' && h <= 'F') v = h - 'A' + 10;
                    else return false;
                    cp = (cp << 4) | v;
                }
                p += 4;
                // surrogate pair
                if (cp >= 0xD800 && cp <= 0xDBFF &&
                    p + 6 <= end && p[0] == '\\' && p[1] == 'u') {
                    unsigned lo = 0; bool ok = true;
                    for (int i = 0; i < 4; ++i) {
                        char h = p[2 + i];
                        unsigned v;
                        if      (h >= '0' && h <= '9') v = h - '0';
                        else if (h >= 'a' && h <= 'f') v = h - 'a' + 10;
                        else if (h >= 'A' && h <= 'F') v = h - 'A' + 10;
                        else { ok = false; break; }
                        lo = (lo << 4) | v;
                    }
                    if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p += 6;
                    }
                }
                // UTF-8 encode
                if (cp < 0x80) {
                    out.push_back((char)cp);
                } else if (cp < 0x800) {
                    out.push_back((char)(0xC0 | (cp >> 6)));
                    out.push_back((char)(0x80 | (cp & 0x3F)));
                } else if (cp < 0x10000) {
                    out.push_back((char)(0xE0 | (cp >> 12)));
                    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back((char)(0x80 | (cp & 0x3F)));
                } else {
                    out.push_back((char)(0xF0 | (cp >> 18)));
                    out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
                    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back((char)(0x80 | (cp & 0x3F)));
                }
                break;
            }
            default: return false;
        }
    }
    return false;
}

bool skip_value(const char*& p, const char* end) {
    skip_ws(p, end);
    if (p >= end) return false;
    char c = *p;
    if (c == '"') {
        ++p;
        while (p < end) {
            if (*p == '\\') p += 2;
            else if (*p == '"') { ++p; return true; }
            else ++p;
        }
        return false;
    }
    if (c == '[' || c == '{') {
        char open = c, close = (c == '[') ? ']' : '}';
        int depth = 0;
        while (p < end) {
            char ch = *p++;
            if (ch == '"') {
                while (p < end) {
                    if (*p == '\\') p += 2;
                    else if (*p == '"') { ++p; break; }
                    else ++p;
                }
            } else if (ch == open) {
                ++depth;
            } else if (ch == close) {
                if (--depth == 0) return true;
            }
        }
        return false;
    }
    if (c == 't' || c == 'f' || c == 'n') {
        while (p < end && *p >= 'a' && *p <= 'z') ++p;
        return true;
    }
    while (p < end) {
        char ch = *p;
        if (ch == ',' || ch == ']' || ch == '}' ||
            ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') break;
        ++p;
    }
    return true;
}

// Plain integers are parsed exactly; floats are truncated toward zero
// (matching Python's int(float)). Returns false without advancing if `p`
// does not start with a number.
bool parse_int_literal(const char*& p, const char* end, int64_t& out) {
    skip_ws(p, end);
    if (p >= end) return false;

    const char* q = p;
    if (*q == '-') ++q;
    if (q >= end || *q < '0' || *q > '9') return false;

    // detect ".", "e", "E"
    bool is_float = false;
    for (const char* s = q; s < end; ++s) {
        char c = *s;
        if (c == '.' || c == 'e' || c == 'E') { is_float = true; break; }
        if (!((c >= '0' && c <= '9') || c == '+' || c == '-')) break;
    }

    if (is_float) {
        // `end` points to the null terminator, so strtod is safe here.
        char* endp = nullptr;
        double d = std::strtod(p, &endp);
        if (endp == p) return false;
        p = endp;
        if      (d >= (double)INT64_MAX) out = INT64_MAX;
        else if (d <= (double)INT64_MIN) out = INT64_MIN;
        else                              out = (int64_t)d;
        return true;
    }

    bool neg = (*p == '-');
    int64_t val = 0;
    bool overflow = false;
    q = p + (neg ? 1 : 0);
    while (q < end && *q >= '0' && *q <= '9') {
        int d = *q - '0';
        if (val > (INT64_MAX - d) / 10) overflow = true;
        else val = val * 10 + d;
        ++q;
    }
    p = q;
    if (overflow) out = neg ? INT64_MIN : INT64_MAX;
    else          out = neg ? -val : val;
    return true;
}

// ---------------------------------------------------------------------------
// Case-insensitive substring search (ASCII; PyPI names are ASCII)
// ---------------------------------------------------------------------------

inline char lower_ascii(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c | 0x20) : c;
}

bool contains_ci(std::string_view haystack, std::string_view needle_folded) {
    if (needle_folded.empty()) return true;
    if (needle_folded.size() > haystack.size()) return false;
    return std::search(
        haystack.begin(), haystack.end(),
        needle_folded.begin(), needle_folded.end(),
        [](char a, char b) { return lower_ascii(a) == b; }
    ) != haystack.end();
}

// ---------------------------------------------------------------------------
// Records and top-N heap
// ---------------------------------------------------------------------------

struct Record {
    std::string name;
    int64_t monthly  = 0;
    int64_t all_time = 0;
    int64_t index    = 0;   // stability tiebreaker
};

struct RecordCmp {
    // Returns true if `a` is *better* than `b`, so `top()` is the worst
    // element (min-heap). "Better" = larger all_time, ties resolved by
    // earlier file position — exactly what heapq.nlargest does.
    bool operator()(const Record& a, const Record& b) const {
        if (a.all_time != b.all_time) return a.all_time > b.all_time;
        return a.index < b.index;
    }
};

using RecordHeap = std::priority_queue<Record, std::vector<Record>, RecordCmp>;

// ---------------------------------------------------------------------------
// Single-pass parse + search
// ---------------------------------------------------------------------------

void search_json_buffer(const std::string& buf,
                        const std::string& path,
                        std::string_view keyword_folded,
                        bool nonzero_only,
                        size_t limit,
                        RecordHeap& heap) {
    const char* p = buf.data();
    const char* end = buf.data() + buf.size();

    skip_ws(p, end);
    if (p >= end || *p != '[') {
        throw std::runtime_error(
            "Invalid JSON in " + path + ": expected a top-level list.");
    }
    ++p;

    int64_t index = 0;
    std::string name;
    int64_t monthly = 0, all_time = 0;

    while (true) {
        skip_ws(p, end);
        if (p >= end) {
            throw std::runtime_error(
                "Failed to read JSON file " + path + ": unexpected end of file.");
        }
        if (*p == ']') { ++p; break; }
        if (*p == ',') { ++p; continue; }

        if (*p != '[') {
            if (!skip_value(p, end)) {
                throw std::runtime_error(
                    "Failed to read JSON file " + path + ": malformed JSON.");
            }
            continue;
        }
        ++p;

        name.clear();
        monthly = 0;
        all_time = 0;
        int field = 0;
        bool ok = true;

        while (true) {
            skip_ws(p, end);
            if (p >= end) { ok = false; break; }
            if (*p == ']') { ++p; break; }
            if (*p == ',') { ++p; continue; }

            if (field == 0 && *p == '"') {
                if (!parse_string(p, end, name)) { ok = false; break; }
            } else if (field == 1 && (*p == '-' || (*p >= '0' && *p <= '9'))) {
                if (!parse_int_literal(p, end, monthly)) {
                    if (!skip_value(p, end)) { ok = false; break; }
                    monthly = 0;
                }
            } else if (field == 2 && (*p == '-' || (*p >= '0' && *p <= '9'))) {
                if (!parse_int_literal(p, end, all_time)) {
                    if (!skip_value(p, end)) { ok = false; break; }
                    all_time = 0;
                }
            } else {
                if (!skip_value(p, end)) { ok = false; break; }
            }
            ++field;
        }
        if (!ok) {
            throw std::runtime_error(
                "Failed to read JSON file " + path + ": malformed JSON.");
        }

        if (field < 3) continue;   // Python: len(item) >= 3
        ++index;

        if (nonzero_only && monthly == 0 && all_time == 0) continue;
        if (!contains_ci(name, keyword_folded)) continue;

        if (heap.size() < limit) {
            heap.push(Record{name, monthly, all_time, index});
        } else {
            const Record& top = heap.top();
            bool better = (all_time > top.all_time) ||
                          (all_time == top.all_time && index < top.index);
            if (better) {
                heap.pop();
                heap.push(Record{name, monthly, all_time, index});
            }
        }
    }

    if (index == 0) {
        throw std::runtime_error(
            "No valid package records found in " + path + ".");
    }
}

// ---------------------------------------------------------------------------
// I/O helpers
// ---------------------------------------------------------------------------

std::string read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open " + path);
    f.seekg(0, std::ios::end);
    std::streamoff size = f.tellg();
    if (size < 0) throw std::runtime_error("cannot size " + path);
    f.seekg(0, std::ios::beg);
    std::string buf;
    buf.resize(static_cast<size_t>(size));
    f.read(buf.data(), size);
    if (!f && !f.eof()) throw std::runtime_error("read failed: " + path);
    return buf;
}

bool file_exists(const std::string& path) {
    std::ifstream f(path);
    return f.good();
}

bool starts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

std::string trim(const std::string& s) {
    auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

void print_help(const char* prog) {
    std::cout <<
        "Usage: " << prog << " [keyword] [options]\n"
        "\n"
        "Search PyPI package names using pip.json.\n"
        "\n"
        "positional arguments:\n"
        "  keyword               substring to search for (case-insensitive)\n"
        "\n"
        "options:\n"
        "  -h, --help            show this help message and exit\n"
        "  -n N, --limit N       maximum results to print (default: "
        << kDefaultLimit << ")\n"
        "  -z, --nonzero         exclude packages with zero monthly and all-time downloads\n"
        "  -j PATH, --json PATH  path to pip.json (default: " << kDefaultPath
        << " or ./pip.json)\n";
}

} // namespace

int main(int argc, char** argv) {
    std::setlocale(LC_NUMERIC, "C");

    std::string keyword;
    bool keyword_set = false;
    int  limit    = kDefaultLimit;
    bool nonzero  = false;
    std::string json_arg;
    bool json_set = false;
    bool end_of_options = false;

    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];

        if (end_of_options) {
            if (!keyword_set) { keyword = arg; keyword_set = true; }
            else { std::cerr << "too many positional arguments\n"; return 2; }
            continue;
        }
        if (arg == "--") { end_of_options = true; continue; }

        if (arg == "-h" || arg == "--help") {
            print_help(argv[0]);
            return 0;
        } else if (arg == "-z" || arg == "--nonzero") {
            nonzero = true;
        } else if (arg == "-n" || arg == "--limit") {
            if (++i >= argc) { std::cerr << "missing value for " << arg << "\n"; return 2; }
            limit = std::atoi(argv[i]);
            if (limit < 0) limit = 0;
        } else if (starts_with(arg, "--limit=")) {
            limit = std::atoi(arg.data() + 8);
            if (limit < 0) limit = 0;
        } else if (starts_with(arg, "-n") && arg.size() > 2) {
            limit = std::atoi(arg.data() + 2);
            if (limit < 0) limit = 0;
        } else if (arg == "-j" || arg == "--json") {
            if (++i >= argc) { std::cerr << "missing value for " << arg << "\n"; return 2; }
            json_arg = argv[i];
            json_set = true;
        } else if (starts_with(arg, "--json=")) {
            json_arg = std::string(arg.substr(7));
            json_set = true;
        } else if (starts_with(arg, "-j") && arg.size() > 2) {
            json_arg = std::string(arg.substr(2));
            json_set = true;
        } else if (!arg.empty() && arg[0] == '-' && arg != "-") {
            std::cerr << "unknown option: " << arg << "\n";
            return 2;
        } else {
            if (!keyword_set) { keyword = arg; keyword_set = true; }
            else { std::cerr << "too many positional arguments\n"; return 2; }
        }
    }

    if (!keyword_set) {
        std::cout << "Search package: " << std::flush;
        std::string line;
        if (std::getline(std::cin, line)) keyword = trim(line);
    }
    if (keyword.empty()) {
        std::cout << "No keyword given.\n";
        return 0;
    }

    // ---- resolve JSON path (matches resolve_json_path) ----
    std::string json_path;
    if (json_set) {
        if (!file_exists(json_arg)) {
            std::cerr << "JSON file not found: " << json_arg << "\n";
            return 1;
        }
        json_path = json_arg;
    } else {
        const char* candidates[] = { kDefaultPath, "pip.json" };
        bool found = false;
        for (const char* c : candidates) {
            if (file_exists(c)) { json_path = c; found = true; break; }
        }
        if (!found) {
            std::cerr << "Could not find pip.json. Put it at "
                      << kDefaultPath << " or provide its location with --json.\n";
            return 1;
        }
    }

    std::cerr << "Searching " << json_path << "...\n";

    // ---- limit <= 0 → no work (matches search_json's early return) ----
    if (limit <= 0) {
        // Python prints "No matches for X." for an empty result set.
        std::cout << "No matches for " << keyword << ".\n";
        return 0;
    }

    // ---- load file ----
    std::string buf;
    try {
        buf = read_file(json_path);
    } catch (const std::exception& e) {
        std::cerr << "Failed to read JSON file " << json_path << ": "
                  << e.what() << "\n";
        return 1;
    }

    // ---- fold keyword once ----
    std::string keyword_folded(keyword);
    for (char& c : keyword_folded) c = lower_ascii(c);

    // ---- search ----
    RecordHeap heap;
    try {
        search_json_buffer(buf, json_path, keyword_folded,
                           nonzero, (size_t)limit, heap);
    } catch (const std::runtime_error& e) {
        std::cerr << e.what() << "\n";
        return 1;
    }

    if (heap.empty()) {
        std::cout << "No matches for " << keyword << ".\n";
        return 0;
    }

    // ---- drain heap (worst-first) and reverse → best-first ----
    std::vector<Record> results;
    results.reserve(heap.size());
    while (!heap.empty()) {
        results.push_back(heap.top());
        heap.pop();
    }
    std::reverse(results.begin(), results.end());

    for (const auto& r : results) {
        std::cout << r.name << ' ' << r.monthly << ' ' << r.all_time << '\n';
    }
    return 0;
}
