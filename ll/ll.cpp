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

static void row(const char* name, const char* color, const char* size, time_t ctime, bool bold_size = true) {
    char sz[16];
    snprintf(sz, sizeof(sz), "%s", size);
    char hhmm[8];
    strftime(hhmm, sizeof(hhmm), "%H:%M", localtime(&ctime));
    char nm[26];
    snprintf(nm, sizeof(nm), "%-25.24s", name);
    printf(CY "05;%sm%s" RST " " CY "05;96m%9s" RST " " CY "05;93m%s" RST "\n",
           color, nm, sz, hhmm);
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

    char sz[16];
    for (auto& f : files) {
        if (f.link) snprintf(sz, sizeof(sz), "symlink");
        else fmt_size(f.size, sz, sizeof(sz));
        std::string nm = f.name + (f.link ? "@" : "");
        row(nm.c_str(), f.link ? "95" : "94", sz, f.ct);
    }
    for (auto& dr : dirs) {
        fmt_size(dr.size, sz, sizeof(sz));
        std::string nm = dr.name + "/";
        row(nm.c_str(), "94", sz, dr.ct);
    }
    return 0;
}

