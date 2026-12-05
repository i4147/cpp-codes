// dedupe.cpp - fast duplicate file finder (C++17, no external deps, Termux friendly)
//
// Build:  clang++ -O3 -std=c++17 -pthread dedupe.cpp -o dedupe
//
// Default run only REPORTS duplicates found under the current directory.
//   -s, --save         write found duplicates to dups.json
//   -r, -d, --remove   actually delete duplicates (keeps one file per group)
//   -n, --dry-run      with -r/-d: show what would be deleted, delete nothing
//   -k, --keep P       first | oldest | newest   (default: oldest)
//   -a, --all          include .git directories
//   -L, --follow-symlinks
//       --no-recursive
//   -j, --jobs N       worker threads (default: cores, max 8)
//   -h, --help
// Total space freed (or reclaimable) is reported at the end.

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

static constexpr size_t QUICK = 4096;
static constexpr size_t CHUNK = 1 << 20;

// ---------------------------------------------------------------- XXH64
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

// ---------------------------------------------------------------- hashing
// For files <= 2*QUICK the quick hash covers the whole file (so it is also the full hash).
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

// ---------------------------------------------------------------- helpers
struct FileInfo {
    fs::path path;
    std::string rel;
    uint64_t size;
    uint64_t dev, ino;
    int64_t mtime_ns;
};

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

static std::string hex64(uint64_t v) {
    char b[17];
    snprintf(b, sizeof b, "%016llx", (unsigned long long)v);
    return b;
}

struct Group {
    uint64_t size;
    uint64_t hash;
    int keep;
    std::vector<int> dups;
};

static void usage() {
    puts("Usage: dedupe [options]\n"
         "  Finds duplicate files by content under the current directory.\n"
         "  Default is report-only.\n\n"
         "  -s, --save           save duplicates to dups.json\n"
         "  -r, -d, --remove     delete duplicates (keep one per group)\n"
         "  -n, --dry-run        with -r/-d: do not delete, just show\n"
         "  -k, --keep POLICY    first | oldest | newest (default oldest)\n"
         "  -a, --all            include .git directories\n"
         "  -L, --follow-symlinks\n"
         "      --no-recursive\n"
         "  -j, --jobs N         worker threads\n"
         "  -h, --help");
}

int main(int argc, char** argv) {
    bool recursive = true, remove_dups = false, save = false, dry = false;
    bool all = false, follow = false;
    std::string keep = "oldest";
    unsigned jobs = std::min(8u, std::max(1u, std::thread::hardware_concurrency()));

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* name) -> std::string {
            if (i + 1 >= argc) { fprintf(stderr, "missing value for %s\n", name); exit(2); }
            return argv[++i];
        };
        if (a == "--no-recursive") recursive = false;
        else if (a == "--save") save = true;
        else if (a == "--remove" || a == "--delete") remove_dups = true;
        else if (a == "--dry-run") dry = true;
        else if (a == "--all") all = true;
        else if (a == "--follow-symlinks") follow = true;
        else if (a == "--keep") keep = need("--keep");
        else if (a == "--jobs") jobs = (unsigned)std::max(1, atoi(need("--jobs").c_str()));
        else if (a == "--help") { usage(); return 0; }
        else if (a.size() >= 2 && a[0] == '-' && a[1] != '-') {
            for (size_t k = 1; k < a.size(); ++k) {
                switch (a[k]) {
                    case 's': save = true; break;
                    case 'r': case 'd': remove_dups = true; break;
                    case 'n': dry = true; break;
                    case 'a': all = true; break;
                    case 'L': follow = true; break;
                    case 'k': keep = need("-k"); break;
                    case 'j': jobs = (unsigned)std::max(1, atoi(need("-j").c_str())); break;
                    case 'h': usage(); return 0;
                    default: fprintf(stderr, "unknown option -%c\n", a[k]); return 2;
                }
            }
        } else { fprintf(stderr, "unknown argument: %s\n", a.c_str()); return 2; }
    }
    if (keep != "first" && keep != "oldest" && keep != "newest") {
        fprintf(stderr, "invalid --keep: %s\n", keep.c_str());
        return 2;
    }

    std::error_code ec;
    fs::path root = fs::current_path(ec);

    // ---- Phase 1: scan, group by size
    puts("Phase 1: Scanning files and grouping by size...");
    std::vector<FileInfo> files;
    size_t total_files = 0;
    {
        auto opts = fs::directory_options::skip_permission_denied;
        if (follow) opts |= fs::directory_options::follow_directory_symlink;
        fs::recursive_directory_iterator it(root, opts, ec), end;
        while (!ec && it != end) {
            const fs::directory_entry& de = *it;
            std::error_code e2;
            std::string name = de.path().filename().string();
            bool is_dir = de.is_directory(e2);
            if (is_dir) {
                if ((!all && name == ".git") || !recursive) it.disable_recursion_pending();
            } else if (!(!all && name == ".git") && de.is_regular_file(e2)) {
                bool is_link = de.is_symlink(e2);
                if (!is_link || follow) {
                    struct stat st;
                    if (stat(de.path().c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                        ++total_files;
                        if (st.st_size > 0) {
                            FileInfo fi;
                            fi.path = de.path();
                            fi.size = (uint64_t)st.st_size;
                            fi.dev = (uint64_t)st.st_dev;
                            fi.ino = (uint64_t)st.st_ino;
                            fi.mtime_ns = (int64_t)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
                            fi.rel = fi.path.lexically_relative(root).string();
                            files.push_back(std::move(fi));
                        }
                    }
                }
            }
            it.increment(ec);
        }
    }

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

    // ---- Phase 2: quick hash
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

    struct Pending { std::pair<uint64_t, uint64_t> key; std::vector<size_t> idx; };
    std::vector<Pending> need_full;
    size_t full_candidates = 0;
    for (auto& kv : quick_groups)
        if (kv.second.size() > 1) { full_candidates += kv.second.size(); need_full.push_back({kv.first, kv.second}); }
    if (need_full.empty()) {
        puts("No duplicates found after quick hash comparison.");
        return 0;
    }
    printf("Phase 2 complete: %zu files in %zu groups need full hash.\n", full_candidates, need_full.size());

    // ---- Phase 3: full hash (skipped for files fully covered by the quick hash)
    puts("Phase 3: Full hash comparison...");
    std::vector<size_t> todo;  // indices into cand
    std::vector<uint64_t> fh(cand.size(), 0);
    std::vector<char> fok(cand.size(), 0);
    for (auto& g : need_full)
        for (size_t i : g.idx) {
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
        for (size_t i : g.idx)
            if (fok[i]) full_groups[{files[cand[i]].size, fh[i]}].push_back(cand[i]);

    // ---- Phase 4: pick keepers
    puts("Phase 4: Processing results...");
    std::vector<Group> groups;
    for (auto& kv : full_groups) {
        if (kv.second.size() < 2) continue;
        std::map<std::pair<uint64_t, uint64_t>, std::vector<int>> by_inode;
        for (int idx : kv.second) by_inode[{files[idx].dev, files[idx].ino}].push_back(idx);
        std::vector<int> reps;
        for (auto& ik : by_inode)
            reps.push_back(*std::min_element(ik.second.begin(), ik.second.end(),
                [&](int a, int b) { return files[a].rel < files[b].rel; }));
        if (reps.size() < 2) continue;
        auto by_path = [&](int a, int b) { return files[a].rel < files[b].rel; };
        int keeper;
        if (keep == "oldest")
            keeper = *std::min_element(reps.begin(), reps.end(), [&](int a, int b) {
                return files[a].mtime_ns != files[b].mtime_ns ? files[a].mtime_ns < files[b].mtime_ns : by_path(a, b);
            });
        else if (keep == "newest")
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

    // ---- optional save
    if (save) {
        FILE* fp = fopen("dups.json", "w");
        if (!fp) {
            perror("dups.json");
        } else {
            fprintf(fp, "{\n  \"scanned_files\": %zu,\n  \"duplicate_files\": %zu,\n  \"reclaimable_bytes\": %llu,\n  \"groups\": [\n",
                    total_files, dup_count, (unsigned long long)reclaimable);
            for (size_t gi = 0; gi < groups.size(); ++gi) {
                const Group& g = groups[gi];
                fprintf(fp, "    {\n      \"size\": %llu,\n      \"hash\": \"%s\",\n      \"keep\": \"%s\",\n      \"duplicates\": [",
                        (unsigned long long)g.size, hex64(g.hash).c_str(), json_escape(files[g.keep].rel).c_str());
                for (size_t di = 0; di < g.dups.size(); ++di)
                    fprintf(fp, "%s\"%s\"", di ? ", " : "", json_escape(files[g.dups[di]].rel).c_str());
                fprintf(fp, "]\n    }%s\n", gi + 1 < groups.size() ? "," : "");
            }
            fputs("  ]\n}\n", fp);
            fclose(fp);
            puts("\nSaved duplicates to dups.json");
        }
    }

    // ---- report-only / dry-run
    if (!remove_dups) {
        printf("\nSummary (report only):\n  Files scanned: %zu\n  Duplicates found: %zu\n  Space reclaimable: %s\n"
               "Run with -r or -d to delete duplicates.\n",
               total_files, dup_count, human(reclaimable).c_str());
        return 0;
    }
    if (dry) {
        printf("\nDry-run: %zu files would be deleted, freeing %s.\n", dup_count, human(reclaimable).c_str());
        return 0;
    }

    // ---- delete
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