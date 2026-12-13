// lsz.cpp - directory lister with sizes, for Termux
// Build: clang++ -std=c++17 -O3 -flto -o lsz lsz.cpp
// Usage: ./lsz [-r] [directory]

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <string>
#include <sys/stat.h>
#include <vector>

static const char* C_LINK = "\x1b[05;95m";
static const char* C_FILE = "\x1b[05;97m";
static const char* C_DIR  = "\x1b[05;94m";
static const char* C_SIZE = "\x1b[05;96m";
static const char* C_TIME = "\x1b[05;93m";
static const char* C_DIM  = "\x1b[2m";
static const char* RESET  = "\x1b[0m";

struct Item {
    std::string name;
    struct stat st;
};

static std::string rjust(const std::string& s, size_t w) {
    if (s.size() >= w) return s;
    return std::string(w - s.size(), ' ') + s;
}

static std::string fsz(uint64_t v) {
    static const char units[] = "BKMGT";
    int idx = (63 - __builtin_clzll(v | 1)) / 10;
    if (idx > 4) idx = 4;
    char buf[32];
    if (idx == 0) {
        std::snprintf(buf, sizeof buf, "%llu%c", (unsigned long long)v, units[0]);
    } else {
        double val = static_cast<double>(v) / static_cast<double>(1ULL << (10 * idx));
        std::snprintf(buf, sizeof buf, "%.1f%c", val, units[idx]);
    }
    return buf;
}

static std::string fmt_time(time_t t) {
    char buf[16];
    struct tm tmv;
    localtime_r(&t, &tmv);
    std::strftime(buf, sizeof buf, "%H:%M", &tmv);
    return buf;
}

static void split_name(const std::string& name, std::string& stem, std::string& suffix) {
    size_t pos = name.rfind('.');
    if (pos != std::string::npos && pos > 0) {
        stem = name.substr(0, pos);
        suffix = name.substr(pos);
    } else {
        stem = name;
        suffix.clear();
    }
}

// Fills the gap between the name (padded to 25 cols) and the size field
// with dim dots, keeping the same total width as before.
static void append_leader(std::string& out, size_t name_len) {
    size_t gap = (name_len < 25 ? 25 - name_len : 0) + 1;
    if (gap < 3) {
        out.append(gap, ' ');
        return;
    }
    out += ' ';
    out += C_DIM;
    out.append(gap - 2, '.');
    out += RESET;
    out += ' ';
}

// Iterative total size of a directory tree. Broken symlinks are skipped,
// symlinks are never followed.
static uint64_t dir_size(const std::string& root) {
    uint64_t total = 0;
    std::vector<std::string> stack;
    stack.push_back(root);

    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();

        DIR* d = opendir(cur.c_str());
        if (!d) continue;

        while (struct dirent* ent = readdir(d)) {
            if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0)
                continue;

            std::string full = cur;
            if (full.empty() || full.back() != '/') full += '/';
            full += ent->d_name;

            struct stat st;
            if (lstat(full.c_str(), &st) != 0) continue;

            if (S_ISLNK(st.st_mode)) {
                struct stat tst;
                if (stat(full.c_str(), &tst) != 0) continue; // broken symlink
                continue;                                    // don't follow links
            }
            if (S_ISDIR(st.st_mode)) {
                stack.push_back(full);
            } else if (S_ISREG(st.st_mode)) {
                total += static_cast<uint64_t>(st.st_size);
            }
        }
        closedir(d);
    }
    return total;
}

// Writes one line. If size is non-null, the dot leader and size column are emitted.
static void emit_line(std::string& out, const char* color, const std::string& label,
                      const uint64_t* size, time_t t) {
    out += color;
    out += label;
    out += RESET;

    if (size) {
        append_leader(out, label.size());
        out += C_SIZE;
        out += rjust(fsz(*size), 9);
        out += RESET;
        out += ' ';
    } else {
        size_t pad = label.size() < 25 ? 25 - label.size() : 0;
        out.append(pad, ' ');
        out += ' ';
    }

    out += C_TIME;
    out += fmt_time(t);
    out += RESET;
    out += '\n';
}

int main(int argc, char** argv) {
    bool reverse = false;
    const char* path = ".";
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-r") == 0) reverse = true;
        else path = argv[i];
    }

    DIR* d = opendir(path);
    if (!d) {
        std::perror(path);
        return 1;
    }

    std::vector<Item> links, files, dirs;
    std::string base = path;
    bool needs_slash = !base.empty() && base.back() != '/';

    while (struct dirent* ent = readdir(d)) {
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0)
            continue;

        std::string full = base;
        if (needs_slash) full += '/';
        full += ent->d_name;

        struct stat st;
        if (lstat(full.c_str(), &st) != 0) continue;

        if (S_ISLNK(st.st_mode)) {
            struct stat tst;
            if (stat(full.c_str(), &tst) != 0) continue; // broken symlink: skip
            links.push_back({ent->d_name, st});
        } else if (S_ISDIR(st.st_mode)) {
            dirs.push_back({ent->d_name, st});
        } else {
            files.push_back({ent->d_name, st});
        }
    }
    closedir(d);

    // Files: by size, descending (reversed with -r)
    std::stable_sort(files.begin(), files.end(), [reverse](const Item& a, const Item& b) {
        return reverse ? a.st.st_size < b.st.st_size : a.st.st_size > b.st.st_size;
    });
    // Directories and links: by name
    auto by_name = [reverse](const Item& a, const Item& b) {
        return reverse ? a.name > b.name : a.name < b.name;
    };
    std::sort(dirs.begin(), dirs.end(), by_name);
    std::sort(links.begin(), links.end(), by_name);

    std::string out;
    out.reserve((links.size() + files.size() + dirs.size()) * 64);

    for (const Item& l : links) {
        std::string label = l.name.substr(0, 24);
        emit_line(out, C_LINK, label, nullptr, l.st.st_ctime);
    }

    for (const Item& f : files) {
        std::string stem, suffix;
        split_name(f.name, stem, suffix);
        std::string label = stem.substr(0, 20) + suffix;
        uint64_t size = static_cast<uint64_t>(f.st.st_size);
        emit_line(out, C_FILE, label, &size, f.st.st_ctime);
    }

    for (const Item& dr : dirs) {
        std::string label = dr.name.substr(0, 24);
        uint64_t size = dir_size(needs_slash ? base + "/" + dr.name : base + dr.name);
        emit_line(out, C_DIR, label, &size, dr.st.st_ctime);
    }

    std::fwrite(out.data(), 1, out.size(), stdout);
    return 0;
}
