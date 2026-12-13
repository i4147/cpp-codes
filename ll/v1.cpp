// Build: clang++ -O2 -std=c++17 fldu.cpp -o fldu
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <ctime>

#include <dirent.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define CY "\x1b["
#define RST "\x1b[0m"

static long long dir_size(const std::string& root) {
    long long total = 0;
    std::vector<std::string> stack{root};
    std::string path;
    while (!stack.empty()) {
        path = stack.back();
        stack.pop_back();
        DIR* d = opendir(path.c_str());
        if (!d) continue;                     // broken symlink / unreadable: skip
        struct dirent* de;
        while ((de = readdir(d))) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            std::string full = path;
            full.reserve(full.size() + 1 + strlen(de->d_name));
            full += '/';
            full += de->d_name;
            struct stat st;
            if (lstat(full.c_str(), &st) != 0) continue;   // vanished / broken: skip
            if (S_ISREG(st.st_mode)) total += st.st_size;
            else if (S_ISDIR(st.st_mode)) stack.push_back(full);
            // symlinks never followed, never summed
        }
        closedir(d);
    }
    return total;
}

static void fmt_size(long long sz, char* out, size_t n) {
    const char* units[] = {"B", "K", "M", "G", "T"};
    double f = (double)sz;
    int u = 0;
    while ((f >= 1024.0 || (u == 0 && f == 0)) && u < 4) {
        if (u == 0 && f == 0) { snprintf(out, n, "0 B"); return; }
        if (f < 1024.0) break;
        f /= 1024.0; u++;
    }
    if (u == 0) snprintf(out, n, "%lld B", sz);
    else snprintf(out, n, "%.3f %sB", f, units[u]);
}

static int terminal_width() {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
        return ws.ws_col;
    return 80;
}

// 25 = max name field, 9 = size field, 5 = time field, 3 = separators.
// Total fixed width of a row = 25 + 9 + 5 + 3 = 42.
static const int NAME_COLS = 25;
static const int SIZE_COLS = 9;
static const int TIME_COLS = 5;

static void row(const char* name, const char* color, const char* size,
                time_t ctime, int name_width, int dots, bool bold_size = true) {
    char sz[SIZE_COLS + 1];
    snprintf(sz, sizeof(sz), "%-*.*s", SIZE_COLS, SIZE_COLS, size);
    char hhmm[8];
    strftime(hhmm, sizeof(hhmm), "%H:%M", localtime(&ctime));

    // Truncate the name to name_width (with "..." if it doesn't fit).
    std::string nm(name);
    if ((int)nm.size() > name_width) {
        if (name_width >= 3)
            nm = nm.substr(0, name_width - 3) + "...";
        else
            nm = nm.substr(0, name_width);
    }

    printf(CY "05;%sm%s" RST          // name (colored)
           CY "02m%s" RST            // dimmed dots
           " " CY "05;96m%9s" RST    // size (cyan)
           " " CY "05;93m%s" RST     // time (yellow)
           "\n",
           color, nm.c_str(),
           std::string(dots, '.').c_str(),
           sz, hhmm);
}

int main(int argc, char** argv) {
    bool reverse = false;
    for (int i = 1; i < argc; i++) if (!strcmp(argv[i], "-r")) reverse = true;

    const char* dir = ".";
    DIR* d = opendir(dir);
    if (!d) { fprintf(stderr, "cannot read %s\n", dir); return 1; }

    struct Item { std::string name; long long size; time_t ct; bool link; };
    std::vector<Item> files, dirs;

    struct dirent* de;
    while ((de = readdir(d))) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        std::string full = std::string(dir) + "/" + de->d_name;
        struct stat st;
        if (lstat(full.c_str(), &st) != 0) continue;       // broken symlink: skip, no crash
        bool link = S_ISLNK(st.st_mode);
        if (S_ISDIR(st.st_mode))
            dirs.push_back({de->d_name, dir_size(full), st.st_ctime, link});
        else
            files.push_back({de->d_name, link ? 0 : st.st_size, st.st_ctime, link});
    }
    closedir(d);

    auto bysize = [reverse](const Item& a, const Item& b) {
        return reverse ? a.size > b.size : a.size < b.size;
    };
    std::sort(files.begin(), files.end(), bysize);
    std::sort(dirs.begin(), dirs.end(), bysize);

    // Compute the widest name (including the trailing '/' or '@').
    int longest = 0;
    for (auto& f : files)
        longest = std::max(longest, (int)f.name.size() + (f.link ? 1 : 0));
    for (auto& dr : dirs)
        longest = std::max(longest, (int)dr.name.size() + 1);

    const int width = terminal_width();
    // Fixed part: size field + time field + two single-space separators.
    const int fixed = SIZE_COLS + TIME_COLS + 2;
    // Available space for name + dots, capped at the longest name.
    int name_width = std::min(longest, std::max(1, width - fixed - 1));
    int dots       = std::max(1, width - fixed - name_width - 1);

    char sz[16];
    for (auto& f : files) {
        if (f.link) snprintf(sz, sizeof(sz), "symlink");
        else fmt_size(f.size, sz, sizeof(sz));
        std::string nm = f.name + (f.link ? "@" : "");
        row(nm.c_str(), f.link ? "95" : "94", sz, f.ct, name_width, dots);
    }
    for (auto& dr : dirs) {
        fmt_size(dr.size, sz, sizeof(sz));
        std::string nm = dr.name + "/";
        row(nm.c_str(), "94", sz, dr.ct, name_width, dots);
    }
    return 0;
}