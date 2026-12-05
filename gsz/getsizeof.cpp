// fsize.cpp - show the size of a local path, a remote file, or a GitHub repo
#include <curl/curl.h>

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace fs = std::filesystem;

static bool g_raw = false;  // --bytes: print exact byte counts only

static const char* kHelp = R"(fsize - show the size of files, folders, URLs and GitHub repos

USAGE
  fsize [options] TARGET...

TARGETS
  Local path   ./file.iso, ~/Downloads, /sdcard/DCIM
               Folders are scanned recursively (symlinks are not followed).
  Remote file  https://example.com/big.zip
               Size comes from the HTTP Content-Length header.
  GitHub repo  https://github.com/owner/repo, gh:owner/repo
               Reports the repo size from the GitHub API and the total
               bytes of source code (languages). Uses GITHUB_TOKEN if set,
               which is required for private repos.

OPTIONS
  -b, --bytes  Print exact byte counts only
  -h, --help   Show this help and exit

EXAMPLES
  fsize .
  fsize ~/storage/downloads/video.mp4
  fsize --bytes /sdcard/Music
  fsize https://example.com/ubuntu.iso
  fsize https://github.com/torvalds/linux
  fsize gh:ggerganov/llama.cpp https://github.com/fmtlib/fmt
  GITHUB_TOKEN=ghp_xxx fsize gh:me/private-repo

EXIT STATUS
  0  all targets measured
  1  at least one target failed
  2  usage error
)";

// ---------- formatting ----------

static std::string fmt_size(uint64_t b) {
    char buf[128];
    if (g_raw) {
        snprintf(buf, sizeof buf, "%llu", (unsigned long long)b);
        return buf;
    }
    static const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = (double)b;
    int i = 0;
    while (v >= 1024.0 && i < 4) { v /= 1024.0; ++i; }
    if (i == 0)
        snprintf(buf, sizeof buf, "%llu B", (unsigned long long)b);
    else
        snprintf(buf, sizeof buf, "%.2f %s (%llu bytes)", v, units[i], (unsigned long long)b);
    return buf;
}

static bool starts_with(const std::string& s, const char* p) {
    return s.rfind(p, 0) == 0;
}

static bool is_http(const std::string& s) {
    return starts_with(s, "http://") || starts_with(s, "https://");
}

static bool is_github_url(const std::string& s) {
    return starts_with(s, "https://github.com/") || starts_with(s, "http://github.com/") ||
           starts_with(s, "https://www.github.com/");
}

// ---------- local ----------

static int measure_local(const std::string& arg) {
    std::error_code ec;
    fs::path p(arg);
    fs::file_status st = fs::status(p, ec);
    if (ec || !fs::exists(st)) {
        fprintf(stderr, "fsize: %s: no such file or directory\n", arg.c_str());
        return 1;
    }

    if (fs::is_regular_file(st)) {
        uint64_t size = fs::file_size(p, ec);
        if (ec) {
            fprintf(stderr, "fsize: %s: %s\n", arg.c_str(), ec.message().c_str());
            return 1;
        }
        printf("%s: %s\n", arg.c_str(), fmt_size(size).c_str());
        return 0;
    }

    if (fs::is_directory(st)) {
        uint64_t total = 0, files = 0, skipped = 0;
        auto opts = fs::directory_options::skip_permission_denied;
        fs::recursive_directory_iterator it(p, opts, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            const fs::directory_entry& e = *it;
            std::error_code e2;
            if (e.is_symlink(e2)) continue;           // avoid loops and double counting
            if (e.is_regular_file(e2)) {
                uint64_t s = e.file_size(e2);
                if (e2) ++skipped;
                else { total += s; ++files; }
            }
        }
        printf("%s: %s (%llu files)\n", arg.c_str(), fmt_size(total).c_str(),
               (unsigned long long)files);
        if (skipped)
            fprintf(stderr, "fsize: warning: %llu files could not be read\n",
                    (unsigned long long)skipped);
        if (ec) {
            fprintf(stderr, "fsize: %s: scan stopped early: %s\n", arg.c_str(),
                    ec.message().c_str());
            return 1;
        }
        return 0;
    }

    fprintf(stderr, "fsize: %s: not a regular file or directory\n", arg.c_str());
    return 1;
}

// ---------- HTTP helpers (libcurl) ----------

struct Reply {
    int64_t length = -1;   // Content-Length
    int64_t total = -1;    // total size from Content-Range
    long status = 0;
    bool keep_body = false;
    std::string body;
};

static size_t on_header(char* buf, size_t size, size_t n, void* ud) {
    auto* r = static_cast<Reply*>(ud);
    std::string line(buf, size * n);
    if (starts_with(line, "HTTP/")) {          // new response (redirect hop or final)
        r->length = -1;
        r->total = -1;
        return size * n;
    }
    auto colon = line.find(':');
    if (colon == std::string::npos) return size * n;
    std::string key = line.substr(0, colon);
    for (auto& ch : key) ch = (char)std::tolower((unsigned char)ch);
    if (key == "content-length") {
        r->length = strtoll(line.c_str() + colon + 1, nullptr, 10);
    } else if (key == "content-range") {
        auto slash = line.rfind('/');
        if (slash != std::string::npos)
            r->total = strtoll(line.c_str() + slash + 1, nullptr, 10);
    }
    return size * n;
}

static size_t on_body(char* buf, size_t size, size_t n, void* ud) {
    auto* r = static_cast<Reply*>(ud);
    if (!r->keep_body) return 0;   // returning 0 aborts: we only needed headers
    r->body.append(buf, size * n);
    return size * n;
}

static bool http(const std::string& url, bool head, const std::vector<std::string>& hdrs,
                 Reply& out, std::string& err) {
    CURL* c = curl_easy_init();
    if (!c) { err = "curl init failed"; return false; }

    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "fsize/1.0");
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &out);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
    if (head) curl_easy_setopt(c, CURLOPT_NOBODY, 1L);

    curl_slist* list = nullptr;
    for (const auto& h : hdrs) list = curl_slist_append(list, h.c_str());
    if (list) curl_easy_setopt(c, CURLOPT_HTTPHEADER, list);

    CURLcode rc = curl_easy_perform(c);
    if (rc == CURLE_OK)
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out.status);
    if (list) curl_slist_free_all(list);
    curl_easy_cleanup(c);

    // CURLE_WRITE_ERROR is our intentional abort when we only wanted headers.
    if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && !out.keep_body)) {
        err = curl_easy_strerror(rc);
        return false;
    }
    return true;
}

// ---------- remote ----------

static int measure_remote(const std::string& url) {
    std::string err;

    // 1) HEAD request: cheapest, gives Content-Length.
    Reply h;
    if (http(url, true, {}, h, err) && h.status >= 200 && h.status < 300 && h.length >= 0) {
        printf("%s: %s\n", url.c_str(), fmt_size((uint64_t)h.length).c_str());
        return 0;
    }

    // 2) Fallback: ask for one byte. Servers that support ranges return the total
    //    in Content-Range; others return the full Content-Length, which we ignore
    //    the body of (the transfer is aborted after the headers).
    Reply g;
    if (http(url, false, {"Range: bytes=0-0"}, g, err)) {
        if (g.total >= 0) {
            printf("%s: %s\n", url.c_str(), fmt_size((uint64_t)g.total).c_str());
            return 0;
        }
        if (g.status == 200 && g.length >= 0) {
            printf("%s: %s\n", url.c_str(), fmt_size((uint64_t)g.length).c_str());
            return 0;
        }
        if (g.status >= 400) {
            fprintf(stderr, "fsize: %s: HTTP %ld\n", url.c_str(), g.status);
            return 1;
        }
    }
    if (!err.empty())
        fprintf(stderr, "fsize: %s: %s\n", url.c_str(), err.c_str());
    else
        fprintf(stderr, "fsize: %s: server did not report a size\n", url.c_str());
    return 1;
}

// ---------- GitHub ----------

// Accepts "gh:owner/repo", "https://github.com/owner/repo[.git][/...]".
static bool parse_repo(const std::string& in, std::string& owner, std::string& repo) {
    std::string s = in;
    if (starts_with(s, "gh:")) s = s.substr(3);
    else if (is_github_url(s)) s = s.substr(s.find("github.com/") + 11);

    auto slash = s.find('/');
    if (slash == std::string::npos) return false;
    owner = s.substr(0, slash);
    repo = s.substr(slash + 1);
    auto next = repo.find('/');
    if (next != std::string::npos) repo = repo.substr(0, next);
    if (repo.size() > 4 && repo.compare(repo.size() - 4, 4, ".git") == 0)
        repo.resize(repo.size() - 4);
    return !owner.empty() && !repo.empty();
}

// Finds `"key": <number>` in a JSON string (first occurrence).
static bool json_find_number(const std::string& json, const char* key, uint64_t& out) {
    auto pos = json.find(key);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos);
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace((unsigned char)json[pos])) ++pos;
    if (pos >= json.size() || !std::isdigit((unsigned char)json[pos])) return false;
    out = strtoull(json.c_str() + pos, nullptr, 10);
    return true;
}

// Sums all numeric values of a flat JSON object such as {"C++": 1234, "C": 56}.
static uint64_t json_sum_values(const std::string& json) {
    uint64_t sum = 0;
    for (size_t i = 0; i < json.size(); ++i) {
        if (json[i] == ':') {
            size_t p = i + 1;
            while (p < json.size() && std::isspace((unsigned char)json[p])) ++p;
            if (p < json.size() && std::isdigit((unsigned char)json[p]))
                sum += strtoull(json.c_str() + p, nullptr, 10);
        }
    }
    return sum;
}

static int measure_github(const std::string& target) {
    std::string owner, repo;
    if (!parse_repo(target, owner, repo)) {
        fprintf(stderr, "fsize: %s: expected gh:owner/repo or https://github.com/owner/repo\n",
                target.c_str());
        return 1;
    }

    std::vector<std::string> hdrs = {"Accept: application/vnd.github+json",
                                     "X-GitHub-Api-Version: 2022-11-28"};
    const char* token = getenv("GITHUB_TOKEN");
    bool has_token = token && *token;
    if (has_token) hdrs.push_back(std::string("Authorization: Bearer ") + token);

    std::string base = "https://api.github.com/repos/" + owner + "/" + repo;
    std::string err;

    Reply info;
    info.keep_body = true;
    if (!http(base, false, hdrs, info, err)) {
        fprintf(stderr, "fsize: %s/%s: %s\n", owner.c_str(), repo.c_str(), err.c_str());
        return 1;
    }
    if (info.status == 404) {
        fprintf(stderr, "fsize: %s/%s: not found%s\n", owner.c_str(), repo.c_str(),
                has_token ? "" : " (if it is private, set GITHUB_TOKEN)");
        return 1;
    }
    if (info.status == 401 || info.status == 403) {
        fprintf(stderr, "fsize: %s/%s: access denied (HTTP %ld). Check GITHUB_TOKEN or rate limits\n",
                owner.c_str(), repo.c_str(), info.status);
        return 1;
    }
    if (info.status != 200) {
        fprintf(stderr, "fsize: %s/%s: HTTP %ld\n", owner.c_str(), repo.c_str(), info.status);
        return 1;
    }

    uint64_t size_kb = 0;
    if (!json_find_number(info.body, "\"size\"", size_kb)) {
        fprintf(stderr, "fsize: %s/%s: unexpected API response\n", owner.c_str(), repo.c_str());
        return 1;
    }

    Reply langs;
    langs.keep_body = true;
    uint64_t code_bytes = 0;
    if (http(base + "/languages", false, hdrs, langs, err) && langs.status == 200)
        code_bytes = json_sum_values(langs.body);

    printf("%s/%s\n", owner.c_str(), repo.c_str());
    printf("  Repository size (GitHub, approximate): %s\n", fmt_size(size_kb * 1024).c_str());
    printf("  Source code (all languages):           %s\n", fmt_size(code_bytes).c_str());
    if (!has_token)
        fprintf(stderr, "note: GITHUB_TOKEN is not set; anonymous GitHub API access is rate limited\n");
    return 0;
}

// ---------- dispatch ----------

static int measure(const std::string& target) {
    if (starts_with(target, "gh:") || is_github_url(target)) return measure_github(target);
    if (is_http(target)) return measure_remote(target);
    return measure_local(target);
}

int main(int argc, char** argv) {
    std::vector<std::string> targets;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            fputs(kHelp, stdout);
            return 0;
        }
        if (a == "-b" || a == "--bytes") {
            g_raw = true;
            continue;
        }
        if (a == "--") {
            for (++i; i < argc; ++i) targets.emplace_back(argv[i]);
            break;
        }
        if (a.size() > 1 && a[0] == '-') {
            fprintf(stderr, "fsize: unknown option '%s'\nTry 'fsize --help' for more information.\n",
                    a.c_str());
            return 2;
        }
        targets.push_back(a);
    }

    if (targets.empty()) {
        fprintf(stderr, "usage: fsize [options] TARGET...\nTry 'fsize --help' for more information.\n");
        return 2;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    int rc = 0;
    for (const auto& t : targets) rc |= measure(t);
    curl_global_cleanup();
    return rc ? 1 : 0;
}
