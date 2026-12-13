// count_files.cpp — fast parallel regular-file counter.
//
// Termux-optimized: relies on readdir's d_type fast path to avoid per-file
// stat() calls, uses openat/fdopendir/fstatat to avoid path concatenation,
// and parallelizes via a shared work queue with graceful load balancing.
//
// Build on Termux:
//   pkg install clang
//   clang++ -O3 -march=native -std=c++17 -pthread -flto -DNDEBUG \
//           count_files.cpp -o count_files
//
// Build elsewhere (portable):
//   g++ -O3 -std=c++17 -pthread count_files.cpp -o count_files
//
#define _GNU_SOURCE 1

#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <getopt.h>
#include <mutex>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
struct Config {
    bool follow      = false;
    bool hidden      = false;
    bool include_git = false;
    bool quiet       = false;
    bool stats       = false;
    int  max_depth   = -1;   // -1 = unlimited
    int  jobs        = 0;    // 0 = auto (CPU count)
    std::vector<std::string> extensions;  // lowercase, leading '.' included
    std::vector<std::string> excludes;    // fnmatch globs
};

// ---------------------------------------------------------------------------
// Shared work queue & counters
// ---------------------------------------------------------------------------
struct Task { int fd; int depth; };

static std::mutex              qmutex;
static std::condition_variable qcv;
static std::deque<Task>        q;
static std::atomic<int>        outstanding{0};
static std::atomic<size_t>     file_count{0};

// Cycle detection for -L/--follow
static std::mutex                    cycle_mutex;
static std::unordered_set<uint64_t>  visited_dirs;

static inline uint64_t hash_dev_ino(dev_t d, ino_t i) {
    return (uint64_t)d * 1000000007ULL ^ (uint64_t)i;
}

// ---------------------------------------------------------------------------
// Fast predicate helpers
// ---------------------------------------------------------------------------
static inline bool is_dot_or_dotdot(const char* n) {
    return n[0] == '.' && (n[1] == '\0' || (n[1] == '.' && n[2] == '\0'));
}

static inline bool is_hidden(const char* n) {
    return n[0] == '.' && n[1] != '\0';
}

static inline bool matches_extension(const char* name, size_t nlen,
                                     const std::vector<std::string>& exts) {
    if (exts.empty()) return true;
    for (const auto& e : exts) {
        if (e.size() <= nlen &&
            strncasecmp(name + nlen - e.size(), e.c_str(), e.size()) == 0)
            return true;
    }
    return false;
}

static inline bool matches_any_pattern(const char* name,
                                       const std::vector<std::string>& pats) {
    for (const auto& p : pats)
        if (fnmatch(p.c_str(), name, 0) == 0) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Core directory scanner (called once per directory)
// ---------------------------------------------------------------------------
static std::vector<Task> process_dir(int dir_fd, int depth, const Config& cfg) {
    std::vector<Task> children;

    DIR* d = fdopendir(dir_fd);
    if (!d) { close(dir_fd); return children; }   // fdopendir failure: fd still ours

    const int dfd = dirfd(d);
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        const char* name = e->d_name;
        if (is_dot_or_dotdot(name)) continue;
        if (!cfg.hidden && is_hidden(name)) continue;
        if (!cfg.excludes.empty() && matches_any_pattern(name, cfg.excludes)) continue;

        unsigned char dt = e->d_type;
        bool is_lnk = (dt == DT_LNK);
        bool is_dir = (dt == DT_DIR);
        bool is_reg = (dt == DT_REG);

        // Slow path: filesystem didn't supply d_type.
        if (dt == DT_UNKNOWN) {
            struct stat st;
            if (fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) continue;
            if      (S_ISLNK(st.st_mode)) is_lnk = true;
            else if (S_ISDIR(st.st_mode)) is_dir = true;
            else if (S_ISREG(st.st_mode)) is_reg = true;
        }

        // Symlinks
        if (is_lnk) {
            if (!cfg.follow) continue;
            struct stat st;
            if (fstatat(dfd, name, &st, 0) != 0) continue;   // follow through
            is_dir = S_ISDIR(st.st_mode);
            is_reg = S_ISREG(st.st_mode);
            if (!is_dir && !is_reg) continue;
        }

        if (is_dir) {
            if (strcmp(name, ".git") == 0 && !cfg.include_git) continue;

            const int child_depth = depth + 1;
            if (cfg.max_depth >= 0 && child_depth >= cfg.max_depth) continue;

            int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
            if (!cfg.follow) flags |= O_NOFOLLOW;
            int cfd = openat(dfd, name, flags);
            if (cfd < 0) continue;

            if (cfg.follow) {
                struct stat st;
                if (fstat(cfd, &st) != 0) { close(cfd); continue; }
                uint64_t key = hash_dev_ino(st.st_dev, st.st_ino);
                std::lock_guard lk(cycle_mutex);
                if (!visited_dirs.insert(key).second) { close(cfd); continue; }
            }
            children.push_back({cfd, child_depth});

        } else if (is_reg) {
            if (matches_extension(name, strlen(name), cfg.extensions))
                file_count.fetch_add(1, std::memory_order_relaxed);
        }
    }
    closedir(d);   // closes dirfd
    return children;
}

// ---------------------------------------------------------------------------
// Worker loop (shared by N threads; also used single-threaded)
// ---------------------------------------------------------------------------
static void worker(const Config* cfg) {
    while (true) {
        Task t;
        {
            std::unique_lock lk(qmutex);
            qcv.wait(lk, [] {
                return !q.empty() ||
                       outstanding.load(std::memory_order_acquire) == 0;
            });
            if (q.empty()) return;              // outstanding == 0 && nothing queued
            t = q.back();
            q.pop_back();
        }
        auto children = process_dir(t.fd, t.depth, *cfg);
        {
            std::lock_guard lk(qmutex);
            outstanding.fetch_add((int)children.size(), std::memory_order_relaxed);
            for (auto& c : children) q.push_back(c);
            outstanding.fetch_sub(1, std::memory_order_acq_rel);
            qcv.notify_all();
        }
    }
}

// ---------------------------------------------------------------------------
// Help text
// ---------------------------------------------------------------------------
static const char* USAGE =
"Usage: count_files [OPTIONS] [PATH]\n"
"\n"
"Count regular files under PATH (default: current directory).\n"
"\n"
"  Fast, parallel, Termux-friendly C++ equivalent of:\n"
"      fd -tf | wc -l\n"
"\n"
"By default skips symlinks, hidden entries, and .git/ directories.\n"
"\n"
"Options:\n"
"  -e, --extension EXT     Filter by extension. Repeatable, and comma-separated\n"
"                          lists are accepted. Case-insensitive; leading dot is\n"
"                          optional. Compound extensions like 'tar.gz' work.\n"
"  -E, --exclude PATTERN   Exclude files/dirs whose name matches glob PATTERN.\n"
"                          Repeatable.\n"
"  -H, --hidden            Include hidden files and directories.\n"
"      --include-git       Do not skip .git/ directories.\n"
"                          (Note: .git is hidden; to include it fully use\n"
"                           -H --include-git.)\n"
"  -d, --max-depth N       Maximum traversal depth.\n"
"                            0 = nothing\n"
"                            1 = direct children of PATH only\n"
"                            2 = one level of recursion\n"
"                            N = N-1 levels of recursion\n"
"  -L, --follow            Follow symlinks (cycle detection enabled).\n"
"  -j, --jobs N            Worker threads (default: auto = CPU count;\n"
"                          0 also means auto).\n"
"  -q, --quiet             No stdout; exit 0 if any file matched, else 1.\n"
"      --stats             Print elapsed time and throughput to stderr.\n"
"  -h, --help              Show this help and exit.\n"
"      --version           Show version and exit.\n"
"\n"
"Examples:\n"
"  # Count every file under the current directory\n"
"  count_files\n"
"\n"
"  # Count Python files only, under ~/src\n"
"  count_files -e py ~/src\n"
"\n"
"  # Count .py AND .js files, excluding node_modules and dist\n"
"  count_files -e py,js -E node_modules -E dist ~/project\n"
"\n"
"  # Count everything under /sdcard/DCIM, including hidden, up to depth 3\n"
"  count_files -H -d 3 /sdcard/DCIM\n"
"\n"
"  # Count .tar.gz archives (compound extension)\n"
"  count_files -e tar.gz ~/backups\n"
"\n"
"  # Follow symlinks and also index .git/history\n"
"  count_files -L -H --include-git\n"
"\n"
"  # Use in a shell conditional (exit code tells you if anything matched)\n"
"  if count_files -q -e md ~/docs; then echo 'has markdown'; fi\n"
"\n"
"  # Performance telemetry (time, throughput)\n"
"  count_files --stats ~/src\n"
"\n"
"  # Explicit single-worker (avoids thread spawn cost on tiny trees)\n"
"  count_files -j 1 .\n"
"\n"
"Termux tips:\n"
"  * pkg install clang, then compile with -O3 -march=native -pthread -flto.\n"
"  * /sdcard is often slow on Android; scan app-private dirs first.\n"
"  * On big.LITTLE SoCs, -j 4 or -j 6 keeps the UI responsive.\n"
"  * Very deep trees benefit from -j = ncpu; very shallow trees from -j 1.\n"
"\n"
"Exit status:\n"
"  0   success (even with zero matches, unless -q)\n"
"  1   -q used and no files matched\n"
"  2   usage error\n";

// ---------------------------------------------------------------------------
// Arg parsing helpers
// ---------------------------------------------------------------------------
static void add_extension_token(const std::string& raw, Config& cfg) {
    std::string s = raw;
    // trim whitespace
    size_t a = 0, b = s.size();
    while (a < b && std::isspace((unsigned char)s[a])) ++a;
    while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
    s = s.substr(a, b - a);
    if (s.empty()) return;
    if (s[0] != '.') s.insert(s.begin(), '.');
    for (auto& ch : s) ch = (char)std::tolower((unsigned char)ch);
    cfg.extensions.push_back(std::move(s));
}

static void add_extension_list(const char* arg, Config& cfg) {
    std::string s = arg;
    size_t start = 0;
    while (true) {
        size_t comma = s.find(',', start);
        if (comma == std::string::npos) {
            add_extension_token(s.substr(start), cfg);
            break;
        }
        add_extension_token(s.substr(start, comma - start), cfg);
        start = comma + 1;
    }
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
int main(int argc, char** argv) {
    static struct option long_opts[] = {
        {"extension",   required_argument, nullptr, 'e'},
        {"exclude",     required_argument, nullptr, 'E'},
        {"hidden",      no_argument,       nullptr, 'H'},
        {"include-git", no_argument,       nullptr, 1001},
        {"max-depth",   required_argument, nullptr, 'd'},
        {"follow",      no_argument,       nullptr, 'L'},
        {"jobs",        required_argument, nullptr, 'j'},
        {"quiet",       no_argument,       nullptr, 'q'},
        {"stats",       no_argument,       nullptr, 1002},
        {"help",        no_argument,       nullptr, 'h'},
        {"version",     no_argument,       nullptr, 1003},
        {nullptr, 0, nullptr, 0},
    };

    Config cfg;
    int c;
    while ((c = getopt_long(argc, argv, "e:E:Hd:Lj:qh", long_opts, nullptr)) != -1) {
        switch (c) {
            case 'e': add_extension_list(optarg, cfg); break;
            case 'E': cfg.excludes.emplace_back(optarg); break;
            case 'H': cfg.hidden = true; break;
            case 'L': cfg.follow = true; break;
            case 'q': cfg.quiet = true; break;
            case 'd': {
                char* end = nullptr;
                long v = std::strtol(optarg, &end, 10);
                if (end == optarg || *end != '\0' || v < 0) {
                    std::fprintf(stderr, "error: invalid --max-depth '%s'\n", optarg);
                    return 2;
                }
                cfg.max_depth = (int)v;
                break;
            }
            case 'j': {
                char* end = nullptr;
                long v = std::strtol(optarg, &end, 10);
                if (end == optarg || *end != '\0' || v < 0) {
                    std::fprintf(stderr, "error: invalid --jobs '%s'\n", optarg);
                    return 2;
                }
                cfg.jobs = (int)v;
                break;
            }
            case 1001: cfg.include_git = true; break;
            case 1002: cfg.stats = true; break;
            case 'h': std::fputs(USAGE, stdout); return 0;
            case 1003: std::puts("count_files 1.0"); return 0;
            default:
                std::fputs(USAGE, stderr);
                return 2;
        }
    }

    // Positional PATH
    std::string root = ".";
    if (optind < argc) {
        root = argv[optind];
        if (optind + 1 < argc) {
            std::fprintf(stderr, "error: at most one PATH is supported\n");
            return 2;
        }
    }

    // --max-depth 0 => nothing at all
    if (cfg.max_depth == 0) {
        if (cfg.quiet) return 1;
        std::puts("0");
        return 0;
    }

    // Stat the root (follow or not)
    struct stat st;
    int stat_rc = cfg.follow ? stat(root.c_str(), &st)
                             : lstat(root.c_str(), &st);
    if (stat_rc != 0) {
        std::fprintf(stderr, "error: %s: %s\n", root.c_str(), std::strerror(errno));
        return 2;
    }

    // Symlink root without --follow: nothing
    if (!cfg.follow && S_ISLNK(st.st_mode)) {
        if (cfg.quiet) return 1;
        std::puts("0");
        return 0;
    }

    // Single-file root
    if (S_ISREG(st.st_mode)) {
        std::string base = root;
        auto slash = base.find_last_of('/');
        if (slash != std::string::npos) base = base.substr(slash + 1);
        bool match = matches_extension(base.c_str(), base.size(), cfg.extensions);
        size_t cnt = match ? 1 : 0;
        if (cfg.quiet) return cnt ? 0 : 1;
        std::printf("%zu\n", cnt);
        return 0;
    }

    if (!S_ISDIR(st.st_mode)) {
        if (cfg.quiet) return 1;
        std::puts("0");
        return 0;
    }

    // Open root directory
    int rootfd = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC |
                                    (cfg.follow ? 0 : O_NOFOLLOW));
    if (rootfd < 0) {
        std::fprintf(stderr, "error: %s: %s\n", root.c_str(), std::strerror(errno));
        return 2;
    }

    if (cfg.follow) {
        struct stat rfd_st;
        if (fstat(rootfd, &rfd_st) == 0)
            visited_dirs.insert(hash_dev_ino(rfd_st.st_dev, rfd_st.st_ino));
    }

    // Seed the work queue
    {
        std::lock_guard lk(qmutex);
        q.push_back({rootfd, 0});
        outstanding.store(1, std::memory_order_release);
    }

    // Worker count
    int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    int workers = cfg.jobs > 0 ? cfg.jobs : ncpu;
    if (workers < 1) workers = 1;

    auto t0 = std::chrono::steady_clock::now();

    if (workers == 1) {
        worker(&cfg);                 // no thread spawn overhead
    } else {
        std::vector<std::thread> threads;
        threads.reserve((size_t)workers);
        for (int i = 0; i < workers; ++i)
            threads.emplace_back(worker, &cfg);
        for (auto& t : threads) t.join();
    }

    auto t1 = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(t1 - t0).count();

    size_t count = file_count.load(std::memory_order_relaxed);

    if (cfg.stats) {
        double rate = elapsed > 0.0 ? (double)count / elapsed : 0.0;
        std::fprintf(stderr, "%zu files in %.1f ms (%.0f files/s)\n",
                     count, elapsed * 1000.0, rate);
    }

    if (cfg.quiet) return count > 0 ? 0 : 1;
    std::printf("%zu\n", count);
    return 0;
}
