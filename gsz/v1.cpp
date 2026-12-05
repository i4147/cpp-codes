// size.cpp - show the size of a local path, a remote file, or a GitHub repo
// Build: g++ -std=c++17 -O2 size.cpp -lcurl -o size
// Run:   ./size /path/to/file_or_dir
//        ./size https://example.com/file.iso
//        ./size owner/repo          (or https://github.com/owner/repo)

#include <curl/curl.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// ---------- Formatting ----------
std::string human(double bytes) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    int u = 0;
    while (bytes >= 1024.0 && u < 4) { bytes /= 1024.0; ++u; }
    std::ostringstream os;
    os << std::fixed << std::setprecision(u == 0 ? 0 : 2) << bytes << " " << units[u];
    return os.str();
}

// ---------- HTTP helpers (libcurl) ----------
struct Response {
    long code = 0;
    std::string body;
    std::string headers;
    std::string error;
};

static size_t writeCb(char* p, size_t s, size_t n, void* ud) {
    static_cast<std::string*>(ud)->append(p, s * n);
    return s * n;
}

Response httpRequest(const std::string& url, const std::vector<std::string>& extra,
                     bool headOnly = false) {
    Response r;
    CURL* curl = curl_easy_init();
    if (!curl) { r.error = "curl init failed"; return r; }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "size-tool/1.0");
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, writeCb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &r.headers);
    if (headOnly) {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else {
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &r.body);
    }

    curl_slist* list = nullptr;
    for (const auto& h : extra) list = curl_slist_append(list, h.c_str());
    if (list) curl_easy_setopt(curl, CURLOPT_HTTPHEADER, list);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        r.error = curl_easy_strerror(res);
    } else {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &r.code);
    }

    curl_slist_free_all(list);
    curl_easy_cleanup(curl);
    return r;
}

// Case-insensitive header lookup; keeps the LAST match (after redirects).
std::string headerValue(const std::string& headers, const std::string& name) {
    std::string value, line;
    std::istringstream in(headers);
    std::string lname = name;
    std::transform(lname.begin(), lname.end(), lname.begin(), ::tolower);
    while (std::getline(in, line)) {
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        std::transform(key.begin(), key.end(), key.begin(), ::tolower);
        if (key == lname) {
            value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
                value.erase(value.begin());
            while (!value.empty() && (value.back() == '\r' || value.back() == ' '))
                value.pop_back();
        }
    }
    return value;
}

// Pull the first number following "key": in a JSON string (simple, no dependency).
long long jsonNumber(const std::string& json, const std::string& key) {
    std::string needle = "\"" + key + "\":";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return -1;
    pos += needle.size();
    while (pos < json.size() && json[pos] == ' ') ++pos;
    return std::atoll(json.c_str() + pos);
}

// ---------- 1. Local file or folder ----------
void showLocal(const std::string& path) {
    std::error_code ec;
    fs::path p(path);

    if (fs::is_regular_file(p, ec)) {
        auto sz = fs::file_size(p, ec);
        std::cout << "Local file: " << p << "\n"
                  << "Size: " << human(static_cast<double>(sz)) << " (" << sz << " bytes)\n";
        return;
    }

    if (fs::is_directory(p, ec)) {
        unsigned long long total = 0, files = 0, skipped = 0;
        auto opts = fs::directory_options::skip_permission_denied;
        for (fs::recursive_directory_iterator it(p, opts, ec), end; it != end; it.increment(ec)) {
            if (ec) { ++skipped; ec.clear(); continue; }
            if (it->is_symlink(ec)) continue;          // avoid double-counting links
            if (!it->is_regular_file(ec)) continue;
            auto sz = it->file_size(ec);
            if (ec) { ++skipped; ec.clear(); continue; }
            total += sz;
            ++files;
        }
        std::cout << "Local folder: " << p << "\n"
                  << "Files: " << files << "\n"
                  << "Total size: " << human(static_cast<double>(total))
                  << " (" << total << " bytes)\n";
        if (skipped) std::cout << "Skipped (unreadable): " << skipped << "\n";
        return;
    }

    std::cerr << "Error: '" << path << "' is not a local file or folder.\n";
}

// ---------- 2. Remote file ----------
void showRemote(const std::string& url) {
    // Cheap path: HEAD request and read Content-Length.
    Response r = httpRequest(url, {}, true);
    if (!r.error.empty()) { std::cerr << "Request failed: " << r.error << "\n"; return; }

    std::string cl = headerValue(r.headers, "Content-Length");
    if (r.code >= 400) {
        std::cerr << "HTTP " << r.code << " for " << url << "\n";
        return;
    }
    if (!cl.empty()) {
        long long bytes = std::atoll(cl.c_str());
        std::cout << "Remote file: " << url << "\n"
                  << "Size: " << human(static_cast<double>(bytes)) << " (" << bytes << " bytes)\n";
        return;
    }

    // Fallback: some servers omit Content-Length on HEAD. Ask for 1 byte and
    // read the total from "Content-Range: bytes 0-0/TOTAL".
    r = httpRequest(url, {"Range: bytes=0-0"}, false);
    std::string range = headerValue(r.headers, "Content-Range");
    auto slash = range.find('/');
    if (slash != std::string::npos) {
        long long bytes = std::atoll(range.c_str() + slash + 1);
        std::cout << "Remote file: " << url << "\n"
                  << "Size: " << human(static_cast<double>(bytes)) << " (" << bytes << " bytes)\n";
    } else {
        std::cout << "Remote file: " << url << "\nSize: unknown (server did not report it)\n";
    }
}

// ---------- 3. GitHub repo ----------
bool parseRepo(std::string in, std::string& owner, std::string& repo) {
    const std::string prefixes[] = {"https://github.com/", "http://github.com/", "github.com/"};
    for (const auto& pre : prefixes)
        if (in.rfind(pre, 0) == 0) { in = in.substr(pre.size()); break; }

    auto slash = in.find('/');
    if (slash == std::string::npos) return false;
    owner = in.substr(0, slash);
    repo = in.substr(slash + 1);
    auto next = repo.find('/');
    if (next != std::string::npos) repo = repo.substr(0, next);
    if (repo.size() > 4 && repo.substr(repo.size() - 4) == ".git") repo.resize(repo.size() - 4);
    return !owner.empty() && !repo.empty();
}

void showGithub(const std::string& owner, const std::string& repo) {
    const char* envToken = std::getenv("GITHUB_TOKEN");
    std::vector<std::string> headers = {
        "Accept: application/vnd.github+json",
        "X-GitHub-Api-Version: 2022-11-28"
    };
    if (envToken && *envToken)
        headers.push_back(std::string("Authorization: Bearer ") + envToken);
    else
        std::cerr << "Note: GITHUB_TOKEN not set; using unauthenticated API (rate-limited, no private repos).\n";

    std::string base = "https://api.github.com/repos/" + owner + "/" + repo;

    Response info = httpRequest(base, headers);
    if (!info.error.empty()) { std::cerr << "Request failed: " << info.error << "\n"; return; }
    if (info.code == 404) { std::cerr << "Repo not found or no access: " << owner << "/" << repo << "\n"; return; }
    if (info.code != 200) { std::cerr << "GitHub API returned HTTP " << info.code << "\n"; return; }

    long long repoKB = jsonNumber(info.body, "size");   // reported by GitHub in KB
    std::string branch = "";
    auto bpos = info.body.find("\"default_branch\":\"");
    if (bpos != std::string::npos) {
        bpos += 18;
        branch = info.body.substr(bpos, info.body.find('"', bpos) - bpos);
    }

    // Accurate source-code size: sum of bytes per language.
    Response langs = httpRequest(base + "/languages", headers);
    unsigned long long codeBytes = 0;
    if (langs.code == 200) {
        const std::string& j = langs.body;
        size_t i = 0;
        while (i < j.size()) {
            if (j[i] == '"') {                                  // key
                size_t end = j.find('"', i + 1);
                if (end == std::string::npos) break;
                size_t k = end + 1;
                while (k < j.size() && (j[k] == ':' || j[k] == ' ')) ++k;
                if (k < j.size() && std::isdigit(static_cast<unsigned char>(j[k])))
                    codeBytes += std::strtoull(j.c_str() + k, nullptr, 10);
                i = end + 1;
            } else {
                ++i;
            }
        }
    }

    std::cout << "GitHub repo: " << owner << "/" << repo
              << (branch.empty() ? "" : " (default branch: " + branch + ")") << "\n";
    if (repoKB >= 0)
        std::cout << "Repo size (GitHub metadata): " << human(repoKB * 1024.0)
                  << " (~" << repoKB << " KB)\n";
    if (langs.code == 200)
        std::cout << "Source code (sum of language bytes): " << human(static_cast<double>(codeBytes))
                  << " (" << codeBytes << " bytes)\n";
    else
        std::cout << "Source code size: unavailable (HTTP " << langs.code << ")\n";
}

// ---------- Input classification ----------
bool isUrl(const std::string& s) {
    return s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage: " << argv[0] << " <local path | URL | owner/repo>\n";
        return 1;
    }
    std::string input = argv[1];
    curl_global_init(CURL_GLOBAL_DEFAULT);

    std::string owner, repo;
    bool isGithub = input.find("github.com/") != std::string::npos && parseRepo(input, owner, repo);

    if (isGithub) {
        showGithub(owner, repo);
    } else if (isUrl(input)) {
        showRemote(input);
    } else if (fs::exists(input)) {
        showLocal(input);
    } else if (parseRepo(input, owner, repo) && input.find('/') != std::string::npos
               && !fs::exists(input)) {
        showGithub(owner, repo);                    // bare "owner/repo"
    } else {
        std::cerr << "Error: could not interpret '" << input << "'.\n";
        curl_global_cleanup();
        return 1;
    }

    curl_global_cleanup();
    return 0;
}
