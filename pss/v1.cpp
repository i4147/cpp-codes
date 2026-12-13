#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

struct PackageRecord {
    std::string name;
    long long monthly_dl;
    long long all_time_dl;
};

const fs::path JSON_PATH = "/sdcard/data/pip.json";
constexpr int DEFAULT_LIMIT = 20;
const char* USAGE = "usage: search_pip [-h] [-n LIMIT] [-z] [-j JSON_PATH] [keyword]";

[[noreturn]] void fail(const std::string& msg) {
    std::cerr << msg << "\n";
    std::exit(1);
}

[[noreturn]] void usage_error(const std::string& prog, const std::string& msg) {
    std::cerr << USAGE << "\n" << prog << ": error: " << msg << "\n";
    std::exit(2);
}

std::string trim(const std::string& s) {
    const char* ws = " \t\n\r\f\v";
    const auto start = s.find_first_not_of(ws);
    if (start == std::string::npos) return "";
    const auto end = s.find_last_not_of(ws);
    return s.substr(start, end - start + 1);
}

std::string ascii_casefold(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Mirrors Python's int(value) for JSON values. Returns 0 wherever Python would raise.
long long to_int(const json& value) {
    if (value.is_boolean()) return value.get<bool>() ? 1 : 0;
    if (value.is_number_integer()) return value.get<long long>();
    if (value.is_number_unsigned()) {
        const auto u = value.get<unsigned long long>();
        if (u > static_cast<unsigned long long>(std::numeric_limits<long long>::max())) return 0;
        return static_cast<long long>(u);
    }
    if (value.is_number_float()) {
        const double d = value.get<double>();
        if (!std::isfinite(d) || std::fabs(d) >= 9.2e18) return 0;
        return static_cast<long long>(d);
    }
    if (value.is_string()) {
        const std::string t = trim(value.get<std::string>());
        try {
            std::size_t used = 0;
            const long long v = std::stoll(t, &used);
            if (used == t.size()) return v;
        } catch (...) {
        }
    }
    return 0;
}

// Mirrors Python's str(value) for the name field.
std::string to_str(const json& value) {
    if (value.is_string()) return value.get<std::string>();
    if (value.is_null()) return "None";
    if (value.is_boolean()) return value.get<bool>() ? "True" : "False";
    return value.dump();
}

std::vector<PackageRecord> load_json_records(const fs::path& json_path) {
    const std::string shown = json_path.string();

    std::ifstream file(json_path);
    if (!file) fail("Failed to read JSON file " + shown + ": cannot open file");

    json data;
    try {
        file >> data;
    } catch (const json::exception& exc) {
        fail("Failed to read JSON file " + shown + ": " + exc.what());
    }

    if (!data.is_array()) fail("Invalid JSON in " + shown + ": expected a top-level list.");

    std::vector<PackageRecord> records;
    for (const auto& item : data) {
        if (item.is_array() && item.size() >= 3) {
            records.push_back({to_str(item[0]), to_int(item[1]), to_int(item[2])});
        }
    }

    if (records.empty()) fail("No valid package records found in " + shown + ".");
    return records;
}

std::vector<PackageRecord> search_json(const fs::path& json_path, const std::string& keyword,
                                       int limit, bool nonzero_only) {
    if (limit <= 0) return {};

    const std::string folded = ascii_casefold(keyword);
    std::vector<PackageRecord> matches;

    for (const auto& rec : load_json_records(json_path)) {
        if (nonzero_only && rec.monthly_dl == 0 && rec.all_time_dl == 0) continue;
        if (ascii_casefold(rec.name).find(folded) != std::string::npos) {
            matches.push_back(rec);
        }
    }

    // Stable sort, descending by all-time downloads, matches heapq.nlargest's tie order.
    std::stable_sort(matches.begin(), matches.end(),
                     [](const PackageRecord& a, const PackageRecord& b) {
                         return a.all_time_dl > b.all_time_dl;
                     });

    if (matches.size() > static_cast<std::size_t>(limit)) {
        matches.resize(static_cast<std::size_t>(limit));
    }
    return matches;
}

fs::path expand_user(const std::string& p) {
    if (p == "~" || p.rfind("~/", 0) == 0) {
        if (const char* home = std::getenv("HOME")) {
            return p == "~" ? fs::path(home) : fs::path(home) / p.substr(2);
        }
    }
    return fs::path(p);
}

fs::path resolve_json_path(const std::optional<std::string>& user_path) {
    if (user_path && !user_path->empty()) {
        const fs::path path = expand_user(*user_path);
        std::error_code ec;
        if (!fs::is_regular_file(path, ec)) fail("JSON file not found: " + path.string());
        return path;
    }

    const fs::path candidates[] = {JSON_PATH, fs::path("pip.json")};
    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (fs::is_regular_file(candidate, ec)) return candidate;
    }

    fail("Could not find pip.json. Put it at /sdcard/data/pip.json or provide its location with --json.");
}

void print_help(const std::string& prog) {
    std::cout << USAGE << "\n\n"
              << "Search PyPI package names using pip.json.\n\n"
              << "positional arguments:\n"
              << "  keyword                  substring to search for (case-insensitive)\n\n"
              << "options:\n"
              << "  -h, --help               show this help message and exit\n"
              << "  -n LIMIT, --limit LIMIT  maximum results to print (default: " << DEFAULT_LIMIT << ")\n"
              << "  -z, --nonzero            exclude packages with zero monthly and all-time downloads\n"
              << "  -j JSON_PATH, --json JSON_PATH\n"
              << "                           path to pip.json (default: /sdcard/data/pip.json or ./pip.json)\n";
    (void)prog;
}

int main(int argc, char* argv[]) {
    const std::string prog = fs::path(argv[0]).filename().string();

    std::optional<std::string> keyword;
    std::optional<std::string> json_arg;
    int limit = DEFAULT_LIMIT;
    bool nonzero = false;
    bool positional_only = false;

    auto take_value = [&](int& i, const std::string& opt) -> std::string {
        if (i + 1 >= argc) usage_error(prog, "argument " + opt + ": expected one argument");
        return argv[++i];
    };

    auto parse_limit = [&](const std::string& s) -> int {
        try {
            std::size_t used = 0;
            const int v = std::stoi(s, &used);
            if (used == s.size()) return v;
        } catch (...) {
        }
        usage_error(prog, "argument -n/--limit: invalid int value: '" + s + "'");
    };

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];

        if (!positional_only && arg == "--") {
            positional_only = true;
            continue;
        }

        if (!positional_only && arg.size() > 1 && arg[0] == '-') {
            if (arg == "-h" || arg == "--help") {
                print_help(prog);
                return 0;
            } else if (arg == "-z" || arg == "--nonzero") {
                nonzero = true;
            } else if (arg == "-n" || arg == "--limit") {
                limit = parse_limit(take_value(i, arg));
            } else if (arg == "-j" || arg == "--json") {
                json_arg = take_value(i, arg);
            } else if (arg.rfind("--limit=", 0) == 0) {
                limit = parse_limit(arg.substr(8));
            } else if (arg.rfind("--json=", 0) == 0) {
                json_arg = arg.substr(7);
            } else {
                usage_error(prog, "unrecognized arguments: " + arg);
            }
            continue;
        }

        if (keyword) usage_error(prog, "unrecognized arguments: " + arg);
        keyword = arg;
    }

    std::string kw;
    if (keyword) {
        kw = *keyword;
    } else {
        std::cout << "Search package: " << std::flush;
        std::string line;
        std::getline(std::cin, line);
        kw = trim(line);
    }

    if (kw.empty()) {
        std::cout << "No keyword given.\n";
        return 0;
    }

    const fs::path json_path = resolve_json_path(json_arg);
    std::cerr << "Searching " << json_path.string() << "...\n";

    const auto results = search_json(json_path, kw, limit, nonzero);
    if (results.empty()) {
        std::cout << "No matches for " << kw << ".\n";
        return 0;
    }

    for (const auto& r : results) {
        std::cout << r.name << ' ' << r.monthly_dl << ' ' << r.all_time_dl << '\n';
    }
    return 0;
}
