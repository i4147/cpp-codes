// dedupe.cpp - duplicate finder + similar-file grouper (C++17, no external deps, Termux friendly)
//
// Build:  clang++ -O3 -std=c++17 -pthread dedupe.cpp -o dedupe
//
// MODE 1 (default): exact duplicates by content. Report-only unless -r/-d.
//   -s, --save           write found duplicates to dups.json
//   -r, -d, --remove     delete duplicates (keep one per group)
//   -n, --dry-run        with -r/-d: show what would be deleted
//   -k, --keep POLICY    first | oldest | newest (default oldest)
//
// MODE 2 (-S / --similar, implied by -g): fuzzy similarity of files (like simz.py)
//   -S, --similar            score every file pair, write JSON report
//       --alg LIST           ssdeep | simhash | minhash | all  (comma list or repeat; default ssdeep)
//       --threshold N        minimum score 0..100 to report (default 0; score 0 is never reported)
//   -g, --group-similar      move same-directory similar files into groupNNN folders
//       --group-mode M       both (name pattern + score) | name | score   (default both)
//       --move-root DIR      where groupNNN folders go (default: cwd)
//       --output FILE        JSON report (default simz.json; moves go to <stem>.groups.json)
//       --same-dir           only compare files in the same directory (much faster)
//       --top N              keep only the N best pairs in the report (0 = all)
//   -n, --dry-run            preview moves, touch nothing
//
// Common filters (both modes):
//       --exclude GLOB       repeatable, matched against relative path and file name
//       --extensions EXT     repeatable / comma list, e.g. .txt,.md
//       --min-size N, --max-size N   bytes, suffixes k/m/g allowed
//       --skip-dir NAME      repeatable directory name to skip
//   -a, --all                include .git directories
//   -L, --follow-symlinks
//       --no-recursive
//   -j, --jobs N             worker threads (default: cores, max 8)
//   -h, --help
//
// Not implemented here (need external libs): tlsh, sdhash.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fnmatch.h>
#include <map>
#include <optional>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

static constexpr size_t QUICK = 4096;
static constexpr size_t CHUNK = 1 << 20;

// ================================================================ XXH64
struct XXH64 {
    static constexpr uint64_t P1 = 11400714785074694791ULL, P2 = 14029467366897019727ULL,
                              P3 = 1609587929392839161ULL, P4 = 9650029242287828579ULL,
                              P5 = 2870177450012600261ULL;
    uint64_t total = 0, v1, v2, v3, v4;
    uint8_t mem[32];
    size_t memsize = 0;

    static uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
    static uint64_t rd64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
    static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
    static uint64_t round(uint64_t acc, uint64_t in) { return rotl(acc + in * P2, 31) * P1; }
    static uint64_t merge(uint64_t h, uint64_t v) { return (h ^ round(0, v)) * P1 + P4; }

    XXH64() { v1 = P1 + P2; v2 = P2; v3 = 0; v4 = 0 - P1; }

    void update(const uint8_t* p, size_t len) {
        total += len;
        if (memsize + len < 32) { memcpy(mem + memsize, p, len); memsize += len; return; }
        if (memsize) {
            size_t fill = 32 - memsize;
            memcpy(mem + memsize, p, fill);
            v1 = round(v1, rd64(mem)); v2 = round(v2, rd64(mem + 8));
            v3 = round(v3, rd64(mem + 16)); v4 = round(v4, rd64(mem + 24));
            p += fill; len -= fill; memsize = 0;
        }
        while (len >= 32) {
            v1 = round(v1, rd64(p)); v2 = round(v2, rd64(p + 8));
            v3 = round(v3, rd64(p + 16)); v4 = round(v4, rd64(p + 24));
            p += 32; len -= 32;
        }
        if (len) { memcpy(mem, p, len); memsize = len; }
    }

    uint64_t digest() const {
        uint64_t h;
        if (total >= 32) {
            h = rotl(v1, 1) + rotl(v2, 7) + rotl(v3, 12) + rotl(v4, 18);
            h = merge(h, v1); h = merge(h, v2); h = merge(h, v3); h = merge(h, v4);
        } else {
            h = P5;
        }
        h += total;
        const uint8_t* p = mem;
        size_t n = memsize;
        while (n >= 8) { h ^= round(0, rd64(p)); h = rotl(h, 27) * P1 + P4; p += 8; n -= 8; }
        if (n >= 4) { h ^= (uint64_t)rd32(p) * P1; h = rotl(h, 23) * P2 + P3; p += 4; n -= 4; }
        while (n) { h ^= (uint64_t)(*p++) * P5; h = rotl(h, 11) * P1; --n; }
        h ^= h >> 33; h *= P2; h ^= h >> 29; h *= P3; h ^= h >> 32;
        return h;
    }
};

// ================================================================ exact-mode hashing
static std::optional<uint64_t> quick_hash(const char* path, uint64_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return std::nullopt;
    uint8_t buf[QUICK];
    XXH64 h;
    ssize_t n = pread(fd, buf, QUICK, 0);
    if (n < 0) { close(fd); return std::nullopt; }
    h.update(buf, (size_t)n);
    if (size > 2 * QUICK) {
        n = pread(fd, buf, QUICK, (off_t)(size - QUICK));
        if (n < 0) { close(fd); return std::nullopt; }
        h.update(buf, (size_t)n);
    } else if (size > QUICK) {
        n = pread(fd, buf, size - QUICK, QUICK);
        if (n < 0) { close(fd); return std::nullopt; }
        h.update(buf, (size_t)n);
    }
    close(fd);
    return h.digest();
}

static std::optional<uint64_t> full_hash(const char* path, std::vector<uint8_t>& buf) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return std::nullopt;
#ifdef POSIX_FADV_SEQUENTIAL
    posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif
    XXH64 h;
    for (;;) {
        ssize_t n = read(fd, buf.data(), buf.size());
        if (n < 0) { close(fd); return std::nullopt; }
        if (n == 0) break;
        h.update(buf.data(), (size_t)n);
    }
    close(fd);
    return h.digest();
}

template <class F>
static void parallel_for(size_t n, unsigned threads, F f) {
    if (!n) return;
    std::atomic<size_t> next{0};
    std::vector<std::thread> ts;
    unsigned t_count = (unsigned)std::min<size_t>(threads, n);
    for (unsigned t = 0; t < t_count; ++t)
        ts.emplace_back([&, t] {
            size_t i;
            while ((i = next.fetch_add(1)) < n) f(i, t);
        });
    for (auto& t : ts) t.join();
}

// ================================================================ similarity hashes
static inline uint64_t mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

// ---- simhash: 64-bit, 3-byte grams (every occurrence votes, same as count-weighted)
static uint64_t simhash64(const uint8_t* p, size_t n) {
    uint32_t ones[64] = {0};
    uint64_t grams = 0;
    auto add = [&](uint64_t h) {
        for (int b = 0; b < 64; ++b) ones[b] += (uint32_t)((h >> b) & 1);
        ++grams;
    };
    if (n < 3) {
        uint64_t g = (uint64_t)n << 40;
        for (size_t i = 0; i < n; ++i) g |= (uint64_t)p[i] << (8 * i);
        add(mix64(g));
    } else {
        uint64_t g = ((uint64_t)p[0] << 8) | p[1];
        for (size_t i = 2; i < n; ++i) {
            g = ((g << 8) | p[i]) & 0xFFFFFFULL;
            add(mix64(g));
        }
    }
    uint64_t out = 0;
    for (int b = 0; b < 64; ++b)
        if (2ULL * ones[b] >= grams) out |= 1ULL << b;
    return out;
}

// ---- minhash: 128 permutations over 5-byte grams
static constexpr int MH = 128;
using MinSig = std::array<uint32_t, MH>;

struct MinTables {
    uint64_t a[MH], b[MH];
    MinTables() {
        for (int k = 0; k < MH; ++k) {
            a[k] = mix64(0xA5A5ULL + (uint64_t)k) | 1ULL;
            b[k] = mix64(0x5A5AULL + (uint64_t)k * 7919ULL);
        }
    }
};

static MinSig minhash128(const uint8_t* p, size_t n) {
    static const MinTables T;
    MinSig s;
    s.fill(0xFFFFFFFFu);
    auto feed = [&](uint64_t g) {
        uint64_t base = mix64(g);
        for (int k = 0; k < MH; ++k) {
            uint32_t v = (uint32_t)((base * T.a[k] + T.b[k]) >> 32);
            if (v < s[k]) s[k] = v;
        }
    };
    if (n < 5) {
        uint64_t g = (uint64_t)n << 48;
        for (size_t i = 0; i < n; ++i) g |= (uint64_t)p[i] << (8 * i);
        feed(g);
    } else {
        uint64_t g = 0;
        for (int i = 0; i < 4; ++i) g = (g << 8) | p[i];
        for (size_t i = 4; i < n; ++i) {
            g = ((g << 8) | p[i]) & 0xFFFFFFFFFFULL;
            feed(g);
        }
    }
    return s;
}

// ---- ssdeep-style context triggered piecewise hash (CTPH)
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static constexpr uint32_t HASH_INIT = 0x28021967u;
static constexpr uint32_t HASH_PRIME = 0x01000193u;

struct Roll {
    uint32_t h1 = 0, h2 = 0, h3 = 0, n = 0;
    uint8_t w[7] = {0, 0, 0, 0, 0, 0, 0};
    uint32_t push(uint8_t c) {
        h2 = h2 - h1 + 7u * c;
        h1 = h1 + c - w[n % 7];
        w[n % 7] = c;
        ++n;
        h3 = (h3 << 5) ^ c;
        return h1 + h2 + h3;
    }
};

static std::string ssdeep_hash(const uint8_t* p, size_t n) {
    uint64_t bs = 3;
    while (bs * 64 < n) bs *= 2;
    char d1[65], d2[33];
    size_t j, k;
    for (;;) {
        j = 0; k = 0;
        Roll r;
        uint32_t h1 = HASH_INIT, h2 = HASH_INIT, last = 0;
        for (size_t i = 0; i < n; ++i) {
            uint8_t c = p[i];
            h1 = (h1 * HASH_PRIME) ^ c;
            h2 = (h2 * HASH_PRIME) ^ c;
            last = r.push(c);
            if (last % bs == bs - 1) {
                d1[j] = B64[h1 & 63];
                if (j < 63) { ++j; h1 = HASH_INIT; }
                if (last % (bs * 2) == bs * 2 - 1) {
                    d2[k] = B64[h2 & 63];
                    if (k < 31) { ++k; h2 = HASH_INIT; }
                }
            }
        }
        if (last != 0) {
            d1[j] = B64[h1 & 63]; ++j;
            d2[k] = B64[h2 & 63]; ++k;
        }
        if (bs > 3 && j < 32) { bs /= 2; continue; }
        break;
    }
    return std::to_string(bs) + ":" + std::string(d1, j) + ":" + std::string(d2, k);
}

static std::string squeeze(const std::string& s) {
    std::string o;
    for (char c : s) {
        size_t m = o.size();
        if (m >= 3 && o[m - 1] == c && o[m - 2] == c && o[m - 3] == c) continue;
        o.push_back(c);
    }
    return o;
}

// insert/delete cost 1, substitution cost 2
static int edit_dist(const std::string& a, const std::string& b) {
    std::vector<int> prev(b.size() + 1), cur(b.size() + 1);
    for (size_t j = 0; j <= b.size(); ++j) prev[j] = (int)j;
    for (size_t i = 1; i <= a.size(); ++i) {
        cur[0] = (int)i;
        for (size_t j = 1; j <= b.size(); ++j)
            cur[j] = std::min({prev[j] + 1, cur[j - 1] + 1, prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 2)});
        std::swap(prev, cur);
    }
    return prev[b.size()];
}

static int ss_score(const std::string& a, const std::string& b, uint64_t bs) {
    if (a.size() < 7 || b.size() < 7) return 0;
    bool common = false;
    for (size_t i = 0; i + 7 <= a.size() && !common; ++i)
        if (b.find(a.compare(i, 7, "") == 0 ? a.substr(i, 7) : a.substr(i, 7)) != std::string::npos) common = true;
    if (!common) return 0;
    int d = edit_dist(a, b);
    int sc = d * 64 / (int)(a.size() + b.size());
    sc = (100 * sc) / 64;
    if (sc > 100) sc = 100;
    sc = 100 - sc;
    if (bs < (99 + 7) / 7 * 3) {
        uint64_t cap = bs / 3 * std::min(a.size(), b.size());
        if ((uint64_t)sc > cap) sc = (int)cap;
    }
    return sc;
}

struct Digest {
    uint64_t bs = 0;
    std::string a, b;
    bool ok = false;
};

static Digest parse_digest(const std::string& d) {
    Digest o;
    size_t c1 = d.find(':');
    if (c1 == std::string::npos) return o;
    size_t c2 = d.find(':', c1 + 1);
    if (c2 == std::string::npos) return o;
    o.bs = strtoull(d.substr(0, c1).c_str(), nullptr, 10);
    o.a = squeeze(d.substr(c1 + 1, c2 - c1 - 1));
    o.b = squeeze(d.substr(c2 + 1));
    o.ok = o.bs != 0;
    return o;
}

static int ssdeep_compare(const std::string& x, const std::string& y) {
    Digest p = parse_digest(x), q = parse_digest(y);
    if (!p.ok || !q.ok) return 0;
    if (p.bs != q.bs && p.bs != q.bs * 2 && q.bs != p.bs * 2) return 0;
    if (p.bs == q.bs) {
        if (p.a == q.a) return 100;
        return std::max(ss_score(p.a, q.a, p.bs), ss_score(p.b, q.b, p.bs * 2));
    }
    if (p.bs == q.bs * 2) return ss_score(p.a, q.b, p.bs);
    return ss_score(p.b, q.a, q.bs);
}

enum Alg { A_SSDEEP = 0, A_SIMHASH = 1, A_MINHASH = 2 };
static const char* ALG_NAMES[] = {"ssdeep", "simhash", "minhash"};

// ================================================================ shared structs/helpers
struct Opts {
    bool recursive = true, remove_dups = false, save = false, dry = false;
    bool all = false, follow = false;
    std::string keep = "oldest";
    unsigned jobs = 1;
    std::vector<std::string> exclude, extensions, skip_dirs;
    uint64_t min_size = 0;
    std::optional<uint64_t> max_size;
    // similarity mode
    bool similar = false, group = false, same_dir = false;
    std::string group_mode = "both";
    std::vector<int> algs;
    int threshold = 0;
    size_t top = 0;
    std::string output = "simz.json";
    std::string move_root;
};

struct FileInfo {
    fs::path path;
    std::string rel;
    std::string name;
    uint64_t size;
    uint64_t dev, ino;
    int64_t mtime_ns;
};

static std::string lower(std::string s) {
    for (auto& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

static std::string commas(uint64_t v) {
    std::string s = std::to_string(v), out;
    int c = 0;
    for (int i = (int)s.size() - 1; i >= 0; --i) {
        out.push_back(s[i]);
        if (++c % 3 == 0 && i) out.push_back(',');
    }
    std::reverse(out.begin(), out.end());
    return out;
}

static std::string human(uint64_t b) {
    char buf[64];
    snprintf(buf, sizeof buf, "%s bytes (%.2f MB)", commas(b).c_str(), b / 1024.0 / 1024.0);
    return buf;
}

static std::string json_escape(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
                else o.push_back((char)c);
        }
    }
    return o;
}

static std::string jstr(const std::string& s) { return "\"" + json_escape(s) + "\""; }

static std::string hex64(uint64_t v) {
    char b[17];
    snprintf(b, sizeof b, "%016llx", (unsigned long long)v);
    return b;
}

static bool write_atomic(const fs::path& path, const std::string& content) {
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    fs::path tmp = path;
    tmp += ".tmp";
    FILE* fp = fopen(tmp.c_str(), "wb");
    if (!fp) { perror(tmp.c_str()); return false; }
    bool ok = fwrite(content.data(), 1, content.size(), fp) == content.size();
    ok = (fclose(fp) == 0) && ok;
    if (!ok) { fs::remove(tmp, ec); return false; }
    fs::rename(tmp, path, ec);
    if (ec) { fprintf(stderr, "rename %s: %s\n", tmp.c_str(), ec.message().c_str()); return false; }
    return true;
}

static std::optional<uint64_t> parse_size(const std::string& s) {
    if (s.empty()) return std::nullopt;
    char* end = nullptr;
    unsigned long long v = strtoull(s.c_str(), &end, 10);
    if (end == s.c_str()) return std::nullopt;
    std::string suf = lower(end);
    if (suf.empty() || suf == "b") return v;
    if (suf == "k" || suf == "kb") return v << 10;
    if (suf == "m" || suf == "mb") return v << 20;
    if (suf == "g" || suf == "gb") return v << 30;
    return std::nullopt;
}

static bool is_group_dir(const std::string& n) {
    if (n.size() < 8 || n.compare(0, 5, "group") != 0) return false;
    for (size_t i = 5; i < n.size(); ++i)
        if (!isdigit((unsigned char)n[i])) return false;
    return true;
}

static std::string suffix_of(const std::string& name) {
    size_t d = name.rfind('.');
    if (d == std::string::npos || d == 0) return "";
    return lower(name.substr(d));
}

static bool passes(const Opts& o, const std::string& rel, const std::string& name, uint64_t size) {
    if (!o.extensions.empty() &&
        std::find(o.extensions.begin(), o.extensions.end(), suffix_of(name)) == o.extensions.end())
        return false;
    for (const auto& pat : o.exclude)
        if (fnmatch(pat.c_str(), rel.c_str(), 0) == 0 || fnmatch(pat.c_str(), name.c_str(), 0) == 0) return false;
    if (size < o.min_size) return false;
    if (o.max_size && size > *o.max_size) return false;
    return true;
}

// ================================================================ scan
static void scan(const Opts& o, const fs::path& root, const std::vector<std::string>& skip_files,
                 std::vector<FileInfo>& files, size_t& total, std::vector<std::string>& errors) {
    auto fopts = fs::directory_options::skip_permission_denied;
    if (o.follow) fopts |= fs::directory_options::follow_directory_symlink;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fopts, ec), end;
    if (ec) { errors.push_back(root.string() + ": " + ec.message()); return; }
    while (it != end) {
        const fs::directory_entry& de = *it;
        std::error_code e2;
        std::string name = de.path().filename().string();
        if (de.is_directory(e2)) {
            bool skip = (!o.all && name == ".git") || (o.similar && is_group_dir(name)) ||
                        std::find(o.skip_dirs.begin(), o.skip_dirs.end(), name) != o.skip_dirs.end();
            if (skip || !o.recursive) it.disable_recursion_pending();
        } else if (!(!o.all && name == ".git") && de.is_regular_file(e2)) {
            bool is_link = de.is_symlink(e2);
            if (!is_link || o.follow) {
                std::string abs = de.path().string();
                if (std::find(skip_files.begin(), skip_files.end(), abs) == skip_files.end()) {
                    struct stat st;
                    if (stat(de.path().c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                        std::string rel = de.path().lexically_relative(root).string();
                        if (passes(o, rel, name, (uint64_t)st.st_size)) {
                            ++total;
                            if (st.st_size > 0) {
                                FileInfo fi;
                                fi.path = de.path();
                                fi.rel = std::move(rel);
                                fi.name = name;
                                fi.size = (uint64_t)st.st_size;
                                fi.dev = (uint64_t)st.st_dev;
                                fi.ino = (uint64_t)st.st_ino;
                                fi.mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
                                files.push_back(std::move(fi));
                            }
                        }
                    }
                }
            }
        }
        it.increment(ec);
        if (ec) { errors.push_back(ec.message()); break; }
    }
}

// ================================================================ MODE 1: exact duplicates
struct Group {
    uint64_t size;
    uint64_t hash;
    int keep;
    std::vector<int> dups;
};

static int run_exact(const Opts& o, std::vector<FileInfo>& files, size_t total_files) {
    const unsigned jobs = o.jobs;
    puts("Phase 1: Grouping by size...");
    std::map<uint64_t, std::vector<int>> by_size;
    for (size_t i = 0; i < files.size(); ++i) by_size[files[i].size].push_back((int)i);
    std::vector<int> cand;
    size_t size_groups = 0;
    for (auto& kv : by_size)
        if (kv.second.size() > 1) { ++size_groups; cand.insert(cand.end(), kv.second.begin(), kv.second.end()); }
    if (cand.empty()) {
        printf("Scanned %zu files. No potential duplicates found.\n", total_files);
        return 0;
    }
    printf("Phase 1 complete: %zu files in %zu size-groups to examine.\n", cand.size(), size_groups);

    puts("Phase 2: Quick hash comparison...");
    std::vector<uint64_t> qh(cand.size());
    std::vector<char> qok(cand.size(), 0);
    parallel_for(cand.size(), jobs, [&](size_t i, unsigned) {
        const FileInfo& f = files[cand[i]];
        auto h = quick_hash(f.path.c_str(), f.size);
        if (h) { qh[i] = *h; qok[i] = 1; }
    });
    std::map<std::pair<uint64_t, uint64_t>, std::vector<size_t>> quick_groups;
    for (size_t i = 0; i < cand.size(); ++i)
        if (qok[i]) quick_groups[{files[cand[i]].size, qh[i]}].push_back(i);

    std::vector<std::vector<size_t>> need_full;
    size_t full_candidates = 0;
    for (auto& kv : quick_groups)
        if (kv.second.size() > 1) { full_candidates += kv.second.size(); need_full.push_back(kv.second); }
    if (need_full.empty()) {
        puts("No duplicates found after quick hash comparison.");
        return 0;
    }
    printf("Phase 2 complete: %zu files in %zu groups need full hash.\n", full_candidates, need_full.size());

    puts("Phase 3: Full hash comparison...");
    std::vector<size_t> todo;
    std::vector<uint64_t> fh(cand.size(), 0);
    std::vector<char> fok(cand.size(), 0);
    for (auto& g : need_full)
        for (size_t i : g) {
            if (files[cand[i]].size <= 2 * QUICK) { fh[i] = qh[i]; fok[i] = 1; }
            else todo.push_back(i);
        }
    std::vector<std::vector<uint8_t>> bufs(jobs, std::vector<uint8_t>(CHUNK));
    parallel_for(todo.size(), jobs, [&](size_t k, unsigned t) {
        size_t i = todo[k];
        auto h = full_hash(files[cand[i]].path.c_str(), bufs[t]);
        if (h) { fh[i] = *h; fok[i] = 1; }
    });
    std::map<std::pair<uint64_t, uint64_t>, std::vector<int>> full_groups;
    for (auto& g : need_full)
        for (size_t i : g)
            if (fok[i]) full_groups[{files[cand[i]].size, fh[i]}].push_back(cand[i]);

    puts("Phase 4: Processing results...");
    std::vector<Group> groups;
    auto by_path = [&](int a, int b) { return files[a].rel < files[b].rel; };
    for (auto& kv : full_groups) {
        if (kv.second.size() < 2) continue;
        std::map<std::pair<uint64_t, uint64_t>, std::vector<int>> by_inode;
        for (int idx : kv.second) by_inode[{files[idx].dev, files[idx].ino}].push_back(idx);
        std::vector<int> reps;
        for (auto& ik : by_inode) reps.push_back(*std::min_element(ik.second.begin(), ik.second.end(), by_path));
        if (reps.size() < 2) continue;
        int keeper;
        if (o.keep == "oldest")
            keeper = *std::min_element(reps.begin(), reps.end(), [&](int a, int b) {
                return files[a].mtime_ns != files[b].mtime_ns ? files[a].mtime_ns < files[b].mtime_ns : by_path(a, b);
            });
        else if (o.keep == "newest")
            keeper = *std::min_element(reps.begin(), reps.end(), [&](int a, int b) {
                return files[a].mtime_ns != files[b].mtime_ns ? files[a].mtime_ns > files[b].mtime_ns : by_path(a, b);
            });
        else
            keeper = *std::min_element(reps.begin(), reps.end(), by_path);
        Group g{kv.first.first, kv.first.second, keeper, {}};
        for (int r : reps) if (r != keeper) g.dups.push_back(r);
        std::sort(g.dups.begin(), g.dups.end(), by_path);
        groups.push_back(std::move(g));
    }
    if (groups.empty()) {
        puts("No duplicate files found.");
        return 0;
    }
    std::sort(groups.begin(), groups.end(), [&](const Group& a, const Group& b) {
        if (a.size != b.size) return a.size > b.size;
        return files[a.keep].rel < files[b.keep].rel;
    });

    size_t dup_count = 0;
    uint64_t reclaimable = 0;
    for (auto& g : groups) { dup_count += g.dups.size(); reclaimable += g.size * g.dups.size(); }

    printf("\nFound %zu duplicate files in %zu groups.\n", dup_count, groups.size());
    for (auto& g : groups) {
        printf("\n[%s bytes x %zu]\n  keep: %s\n", commas(g.size).c_str(), g.dups.size() + 1, files[g.keep].rel.c_str());
        for (int d : g.dups) printf("  dup:  %s\n", files[d].rel.c_str());
    }

    if (o.save) {
        std::string js = "{\n  \"scanned_files\": " + std::to_string(total_files) +
                         ",\n  \"duplicate_files\": " + std::to_string(dup_count) +
                         ",\n  \"reclaimable_bytes\": " + std::to_string(reclaimable) + ",\n  \"groups\": [\n";
        for (size_t gi = 0; gi < groups.size(); ++gi) {
            const Group& g = groups[gi];
            js += "    {\n      \"size\": " + std::to_string(g.size) + ",\n      \"hash\": \"" + hex64(g.hash) +
                  "\",\n      \"keep\": " + jstr(files[g.keep].rel) + ",\n      \"duplicates\": [";
            for (size_t di = 0; di < g.dups.size(); ++di) js += (di ? ", " : "") + jstr(files[g.dups[di]].rel);
            js += std::string("]\n    }") + (gi + 1 < groups.size() ? "," : "") + "\n";
        }
        js += "  ]\n}\n";
        if (write_atomic("dups.json", js)) puts("\nSaved duplicates to dups.json");
    }

    if (!o.remove_dups) {
        printf("\nSummary (report only):\n  Files scanned: %zu\n  Duplicates found: %zu\n  Space reclaimable: %s\n"
               "Run with -r or -d to delete duplicates.\n",
               total_files, dup_count, human(reclaimable).c_str());
        return 0;
    }
    if (o.dry) {
        printf("\nDry-run: %zu files would be deleted, freeing %s.\n", dup_count, human(reclaimable).c_str());
        return 0;
    }

    size_t removed = 0, failed = 0;
    uint64_t freed = 0;
    for (auto& g : groups)
        for (int d : g.dups) {
            if (unlink(files[d].path.c_str()) == 0) {
                freed += files[d].size;
                ++removed;
                printf("Deleted: %s (%s bytes)\n", files[d].rel.c_str(), commas(files[d].size).c_str());
            } else {
                ++failed;
                fprintf(stderr, "Failed: %s - %s\n", files[d].rel.c_str(), strerror(errno));
            }
        }
    printf("\nSummary:\n  Files scanned: %zu\n  Duplicates found: %zu\n  Successfully deleted: %zu\n", total_files, dup_count, removed);
    if (failed) printf("  Failed to delete: %zu\n", failed);
    printf("  Total space freed: %s\n", human(freed).c_str());
    return failed ? 1 : 0;
}

// ================================================================ MODE 2: similarity
struct UnionFind {
    std::vector<int> parent, rnk;
    explicit UnionFind(size_t n) : parent(n), rnk(n, 0) { for (size_t i = 0; i < n; ++i) parent[i] = (int)i; }
    int find(int x) {
        while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; }
        return x;
    }
    void unite(int a, int b) {
        a = find(a); b = find(b);
        if (a == b) return;
        if (rnk[a] < rnk[b]) std::swap(a, b);
        parent[b] = a;
        if (rnk[a] == rnk[b]) ++rnk[a];
    }
};

static bool is_name_pair(const std::string& a, const std::string& b) {
    for (int dir = 0; dir < 2; ++dir) {
        const std::string& orig = dir ? b : a;
        const std::string& cand = dir ? a : b;
        for (size_t i = 0; i <= orig.size(); ++i)
            if (i == orig.size() || orig[i] == '.')
                if (orig.substr(0, i) + "_1" + orig.substr(i) == cand) return true;
    }
    return false;
}

struct PairRec {
    int alg, a, b, score;
};

static int run_similar(const Opts& o, std::vector<FileInfo>& files, size_t total_files,
                       std::vector<std::string>& errors, const fs::path& root) {
    const size_t n = files.size();
    const bool name_only = o.group && o.group_mode == "name";
    fs::path out_path = fs::absolute(o.output).lexically_normal();

    // parent directory ids
    std::unordered_map<std::string, int> pid;
    std::vector<int> par(n);
    for (size_t i = 0; i < n; ++i) {
        std::string pp = files[i].path.parent_path().string();
        auto it = pid.emplace(pp, (int)pid.size()).first;
        par[i] = it->second;
    }

    UnionFind uf(n);
    std::vector<PairRec> pairs;
    std::map<int, size_t> hashed_count;

    if (name_only) {
        puts("Name-only grouping: skipping hashing.");
        std::unordered_map<std::string, int> by_full;
        for (size_t i = 0; i < n; ++i) by_full[files[i].path.string()] = (int)i;
        for (size_t i = 0; i < n; ++i) {
            const std::string& fname = files[i].name;
            std::string parent = files[i].path.parent_path().string();
            for (size_t k = 0; k <= fname.size(); ++k)
                if (k == fname.size() || fname[k] == '.') {
                    auto f = by_full.find(parent + "/" + fname.substr(0, k) + "_1" + fname.substr(k));
                    if (f != by_full.end()) uf.unite((int)i, f->second);
                }
        }
    } else {
        // ---- hash
        std::vector<std::string> ss(n);
        std::vector<uint64_t> sh(n, 0);
        std::vector<MinSig> mh;
        bool want[3] = {false, false, false};
        for (int a : o.algs) want[a] = true;
        if (want[A_MINHASH]) mh.resize(n);
        std::vector<std::array<char, 3>> ok(n, std::array<char, 3>{0, 0, 0});
        std::vector<std::string> err(n);
        printf("Hashing %zu files (%s)...\n", n, [&] {
            std::string s;
            for (int a : o.algs) s += (s.empty() ? "" : ",") + std::string(ALG_NAMES[a]);
            return s;
        }().c_str());
        parallel_for(n, o.jobs, [&](size_t i, unsigned) {
            const FileInfo& f = files[i];
            int fd = open(f.path.c_str(), O_RDONLY);
            if (fd < 0) { err[i] = f.rel + ": " + strerror(errno); return; }
            void* m = mmap(nullptr, f.size, PROT_READ, MAP_PRIVATE, fd, 0);
            close(fd);
            if (m == MAP_FAILED) { err[i] = f.rel + ": " + strerror(errno); return; }
            madvise(m, f.size, MADV_SEQUENTIAL);
            const uint8_t* p = (const uint8_t*)m;
            if (want[A_SSDEEP]) { ss[i] = ssdeep_hash(p, f.size); ok[i][A_SSDEEP] = 1; }
            if (want[A_SIMHASH]) { sh[i] = simhash64(p, f.size); ok[i][A_SIMHASH] = 1; }
            if (want[A_MINHASH]) { mh[i] = minhash128(p, f.size); ok[i][A_MINHASH] = 1; }
            munmap(m, f.size);
        });
        for (auto& e : err) if (!e.empty()) errors.push_back(e);

        auto score = [&](int alg, int i, int j) -> int {
            if (alg == A_SSDEEP) return ssdeep_compare(ss[i], ss[j]);
            if (alg == A_SIMHASH)
                return 100 - (int)std::lround(100.0 * __builtin_popcountll(sh[i] ^ sh[j]) / 64.0);
            int eq = 0;
            for (int k = 0; k < MH; ++k) eq += mh[i][k] == mh[j][k];
            return (int)std::lround(100.0 * eq / MH);
        };

        // ---- comparison buckets
        std::vector<std::vector<int>> buckets;
        if (o.same_dir) {
            std::map<int, std::vector<int>> bp;
            for (size_t i = 0; i < n; ++i) bp[par[i]].push_back((int)i);
            for (auto& kv : bp) if (kv.second.size() > 1) buckets.push_back(std::move(kv.second));
        } else {
            std::vector<int> allv(n);
            for (size_t i = 0; i < n; ++i) allv[i] = (int)i;
            buckets.push_back(std::move(allv));
        }
        std::vector<std::pair<size_t, size_t>> rows;
        for (size_t b = 0; b < buckets.size(); ++b)
            for (size_t i = 0; i + 1 < buckets[b].size(); ++i) rows.push_back({b, i});

        for (int alg : o.algs) {
            size_t cnt = 0;
            for (size_t i = 0; i < n; ++i) cnt += ok[i][alg];
            hashed_count[alg] = cnt;
            printf("Comparing %s (%zu files)...\n", ALG_NAMES[alg], cnt);
            std::vector<std::vector<PairRec>> local(o.jobs);
            parallel_for(rows.size(), o.jobs, [&](size_t r, unsigned t) {
                const auto& bk = buckets[rows[r].first];
                int a = bk[rows[r].second];
                if (!ok[a][alg]) return;
                for (size_t q = rows[r].second + 1; q < bk.size(); ++q) {
                    int b = bk[q];
                    if (!ok[b][alg]) continue;
                    int sc = score(alg, a, b);
                    if (sc == 0 || sc < o.threshold) continue;
                    local[t].push_back({alg, a, b, sc});
                }
            });
            for (auto& v : local) pairs.insert(pairs.end(), v.begin(), v.end());
        }

        // ---- grouping from pairs
        if (o.group)
            for (const auto& pr : pairs) {
                if (par[pr.a] != par[pr.b]) continue;
                if (o.group_mode == "score" || is_name_pair(files[pr.a].name, files[pr.b].name))
                    uf.unite(pr.a, pr.b);
            }

        std::sort(pairs.begin(), pairs.end(), [&](const PairRec& x, const PairRec& y) {
            if (x.score != y.score) return x.score > y.score;
            if (x.alg != y.alg) return x.alg < y.alg;
            if (files[x.a].rel != files[y.a].rel) return files[x.a].rel < files[y.a].rel;
            return files[x.b].rel < files[y.b].rel;
        });
    }

    size_t pair_total = pairs.size();
    if (o.top && pairs.size() > o.top) pairs.resize(o.top);

    // ---- groups
    std::vector<std::vector<int>> groups;
    if (o.group) {
        std::map<int, std::vector<int>> bk;
        for (size_t i = 0; i < n; ++i) bk[uf.find((int)i)].push_back((int)i);
        for (auto& kv : bk)
            if (kv.second.size() > 1) {
                std::sort(kv.second.begin(), kv.second.end(),
                          [&](int a, int b) { return files[a].rel < files[b].rel; });
                groups.push_back(std::move(kv.second));
            }
        std::sort(groups.begin(), groups.end(), [&](const std::vector<int>& x, const std::vector<int>& y) {
            size_t m = std::min(x.size(), y.size());
            for (size_t i = 0; i < m; ++i)
                if (files[x[i]].rel != files[y[i]].rel) return files[x[i]].rel < files[y[i]].rel;
            return x.size() < y.size();
        });
    }

    // ---- report
    std::string js = "{\n  \"files\": " + std::to_string(total_files) + ",\n  \"threshold\": " +
                     std::to_string(o.threshold) + ",\n  \"algorithms\": [";
    for (size_t i = 0; i < o.algs.size(); ++i) js += (i ? ", " : "") + jstr(ALG_NAMES[o.algs[i]]);
    js += "],\n  \"hashed\": {";
    {
        bool first = true;
        for (auto& kv : hashed_count) {
            js += std::string(first ? "" : ", ") + jstr(ALG_NAMES[kv.first]) + ": " + std::to_string(kv.second);
            first = false;
        }
    }
    js += "},\n  \"total_pairs\": " + std::to_string(pair_total) + ",\n  \"pairs\": [";
    for (size_t i = 0; i < pairs.size(); ++i) {
        const PairRec& r = pairs[i];
        js += std::string(i ? ",\n    " : "\n    ") + "{\"algorithm\": " + jstr(ALG_NAMES[r.alg]) +
              ", \"file1\": " + jstr(files[r.a].rel) + ", \"file2\": " + jstr(files[r.b].rel) +
              ", \"similarity_score\": " + std::to_string(r.score) + "}";
    }
    js += pairs.empty() ? "]" : "\n  ]";
    js += ",\n  \"errors\": [";
    for (size_t i = 0; i < errors.size(); ++i) js += (i ? ", " : "") + jstr(errors[i]);
    js += "]";
    if (o.group) {
        js += ",\n  \"group_mode\": " + jstr(o.group_mode) + ",\n  \"groups\": [";
        for (size_t gi = 0; gi < groups.size(); ++gi) {
            js += gi ? ", [" : "[";
            for (size_t k = 0; k < groups[gi].size(); ++k) js += (k ? ", " : "") + jstr(files[groups[gi][k]].rel);
            js += "]";
        }
        js += "]";
    }
    js += "\n}\n";
    if (!write_atomic(out_path, js)) return 1;

    // ---- move groups
    if (o.group && !groups.empty()) {
        fs::path mroot = fs::absolute(o.move_root.empty() ? root : fs::path(o.move_root)).lexically_normal();
        std::string moves = "[";
        int index = 0;
        size_t moved = 0, move_fail = 0, files_in_groups = 0;
        for (size_t gi = 0; gi < groups.size(); ++gi) {
            fs::path dest;
            for (;;) {
                char nm[32];
                snprintf(nm, sizeof nm, "group%03d", ++index);
                dest = mroot / nm;
                std::error_code ec;
                if (!fs::exists(dest, ec)) break;
            }
            moves += std::string(gi ? ",\n  " : "\n  ") + "{\"destination\": " + jstr(dest.string()) + ", \"files\": [";
            for (size_t k = 0; k < groups[gi].size(); ++k)
                moves += (k ? ", " : "") + jstr(files[groups[gi][k]].path.string());
            moves += "]}";
            files_in_groups += groups[gi].size();
            if (o.dry) continue;
            std::error_code ec;
            fs::create_directories(dest, ec);
            for (int idx : groups[gi]) {
                fs::path target = dest / files[idx].name;
                if (fs::exists(target, ec)) {
                    ++move_fail;
                    errors.push_back(target.string() + ": already exists");
                    continue;
                }
                fs::rename(files[idx].path, target, ec);
                if (ec == std::errc::cross_device_link) {
                    std::error_code e3;
                    fs::copy_file(files[idx].path, target, e3);
                    if (!e3) fs::remove(files[idx].path, e3);
                    ec = e3;
                }
                if (ec) {
                    ++move_fail;
                    errors.push_back(files[idx].rel + ": " + ec.message());
                } else {
                    ++moved;
                }
            }
        }
        moves += "\n]\n";
        fs::path moves_path = out_path;
        moves_path.replace_filename(out_path.stem().string() + ".groups.json");
        write_atomic(moves_path, moves);
        printf("%s %zu file(s) into %zu group(s): %s\n", o.dry ? "Would move" : "Moved",
               o.dry ? files_in_groups : moved, groups.size(), moves_path.c_str());
        if (move_fail) printf("  %zu move(s) failed (see errors)\n", move_fail);
    }

    printf("Report: %s (%zu pairs, %zu errors)\n", out_path.c_str(), pair_total, errors.size());
    return 0;
}

// ================================================================ CLI
static void usage() {
    puts("Usage: dedupe [options]\n\n"
         "Exact duplicates (default, report-only):\n"
         "  -s, --save           save duplicates to dups.json\n"
         "  -r, -d, --remove     delete duplicates (keep one per group)\n"
         "  -n, --dry-run        do not delete / move, just show\n"
         "  -k, --keep POLICY    first | oldest | newest (default oldest)\n\n"
         "Similarity mode:\n"
         "  -S, --similar        score file pairs and write a JSON report\n"
         "      --alg LIST       ssdeep | simhash | minhash | all (default ssdeep)\n"
         "      --threshold N    minimum score 0..100\n"
         "  -g, --group-similar  move similar same-directory files into groupNNN folders\n"
         "      --group-mode M   both | name | score (default both)\n"
         "      --move-root DIR  destination root for groupNNN (default cwd)\n"
         "      --output FILE    report path (default simz.json)\n"
         "      --same-dir       only compare files in the same directory\n"
         "      --top N          keep only the N best pairs in the report\n\n"
         "Filters:\n"
         "      --exclude GLOB   (repeatable)\n"
         "      --extensions E   (repeatable or comma list)\n"
         "      --min-size N / --max-size N   bytes, k/m/g suffix ok\n"
         "      --skip-dir NAME  (repeatable)\n"
         "  -a, --all            include .git\n"
         "  -L, --follow-symlinks\n"
         "      --no-recursive\n"
         "  -j, --jobs N\n"
         "  -h, --help");
}

static void split_commas(const std::string& s, std::vector<std::string>& out) {
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t c = s.find(',', pos);
        if (c == std::string::npos) c = s.size();
        if (c > pos) out.push_back(s.substr(pos, c - pos));
        pos = c + 1;
    }
}

int main(int argc, char** argv) {
    Opts o;
    o.jobs = std::min(8u, std::max(1u, std::thread::hardware_concurrency()));

    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        size_t eq = a.find('=');
        if (a.rfind("--", 0) == 0 && eq != std::string::npos) {
            args.push_back(a.substr(0, eq));
            args.push_back(a.substr(eq + 1));
        } else {
            args.push_back(a);
        }
    }
    std::vector<std::string> alg_names;
    auto die = [](const std::string& m) { fprintf(stderr, "dedupe: %s\n", m.c_str()); exit(2); };

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto need = [&](const char* name) -> std::string {
            if (i + 1 >= args.size()) die(std::string("missing value for ") + name);
            return args[++i];
        };
        auto num = [&](const char* name) -> long {
            std::string v = need(name);
            char* end = nullptr;
            long x = strtol(v.c_str(), &end, 10);
            if (end == v.c_str() || *end) die(std::string("invalid number for ") + name + ": " + v);
            return x;
        };
        auto size_arg = [&](const char* name) -> uint64_t {
            std::string v = need(name);
            auto s = parse_size(v);
            if (!s) die(std::string("invalid size for ") + name + ": " + v);
            return *s;
        };
        if (a == "--no-recursive") o.recursive = false;
        else if (a == "--save") o.save = true;
        else if (a == "--remove" || a == "--delete") o.remove_dups = true;
        else if (a == "--dry-run") o.dry = true;
        else if (a == "--all") o.all = true;
        else if (a == "--follow-symlinks") o.follow = true;
        else if (a == "--keep") o.keep = need("--keep");
        else if (a == "--jobs") o.jobs = (unsigned)std::max(1L, num("--jobs"));
        else if (a == "--similar") o.similar = true;
        else if (a == "--group-similar") o.group = true;
        else if (a == "--group-mode") o.group_mode = need("--group-mode");
        else if (a == "--alg") split_commas(need("--alg"), alg_names);
        else if (a == "--threshold") o.threshold = (int)num("--threshold");
        else if (a == "--top") o.top = (size_t)std::max(0L, num("--top"));
        else if (a == "--output") o.output = need("--output");
        else if (a == "--move-root") o.move_root = need("--move-root");
        else if (a == "--same-dir") o.same_dir = true;
        else if (a == "--exclude") o.exclude.push_back(need("--exclude"));
        else if (a == "--skip-dir") o.skip_dirs.push_back(need("--skip-dir"));
        else if (a == "--extensions") {
            std::vector<std::string> tmp;
            split_commas(need("--extensions"), tmp);
            for (auto& e : tmp) { e = lower(e); if (e[0] != '.') e = "." + e; o.extensions.push_back(e); }
        }
        else if (a == "--min-size") o.min_size = size_arg("--min-size");
        else if (a == "--max-size") o.max_size = size_arg("--max-size");
        else if (a == "--help") { usage(); return 0; }
        else if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
            for (size_t k = 1; k < a.size(); ++k) {
                switch (a[k]) {
                    case 's': o.save = true; break;
                    case 'r': case 'd': o.remove_dups = true; break;
                    case 'n': o.dry = true; break;
                    case 'a': o.all = true; break;
                    case 'L': o.follow = true; break;
                    case 'S': o.similar = true; break;
                    case 'g': o.group = true; break;
                    case 'k': o.keep = need("-k"); break;
                    case 'j': o.jobs = (unsigned)std::max(1L, num("-j")); break;
                    case 'h': usage(); return 0;
                    default: die(std::string("unknown option -") + a[k]);
                }
            }
        } else die("unknown argument: " + a);
    }

    if (o.keep != "first" && o.keep != "oldest" && o.keep != "newest") die("invalid --keep: " + o.keep);
    if (o.group) o.similar = true;
    if (o.group_mode != "both" && o.group_mode != "name" && o.group_mode != "score") die("invalid --group-mode");
    if (o.threshold < 0 || o.threshold > 100) die("threshold must be between 0 and 100");
    if (o.max_size && *o.max_size < o.min_size) die("max-size must be >= min-size");
    if (o.similar && o.remove_dups) die("-r/-d only applies to exact-duplicate mode (use -g to group similar files)");
    if (alg_names.empty()) alg_names.push_back("ssdeep");
    for (auto& nm : alg_names) {
        std::string l = lower(nm);
        if (l == "all") { o.algs = {A_SSDEEP, A_SIMHASH, A_MINHASH}; break; }
        int id = l == "ssdeep" ? A_SSDEEP : l == "simhash" ? A_SIMHASH : l == "minhash" ? A_MINHASH : -1;
        if (id < 0) die("unsupported algorithm '" + nm + "' (available: ssdeep, simhash, minhash, all; tlsh/sdhash not implemented)");
        if (std::find(o.algs.begin(), o.algs.end(), id) == o.algs.end()) o.algs.push_back(id);
    }

    std::error_code ec;
    fs::path root = fs::current_path(ec);

    std::vector<std::string> skip_files;
    if (o.similar) {
        fs::path op = fs::absolute(o.output).lexically_normal();
        skip_files.push_back(op.string());
        fs::path gp = op;
        gp.replace_filename(op.stem().string() + ".groups.json");
        skip_files.push_back(gp.string());
    }

    std::vector<FileInfo> files;
    size_t total = 0;
    std::vector<std::string> errors;
    printf("Scanning files%s...\n", o.similar ? "" : " (phase 0)");
    scan(o, root, skip_files, files, total, errors);

    if (o.similar) return run_similar(o, files, total, errors, root);
    for (auto& e : errors) fprintf(stderr, "warning: %s\n", e.c_str());
    return run_exact(o, files, total);
}