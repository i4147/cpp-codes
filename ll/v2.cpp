// lsz.cpp - fast directory listing with sizes for Termux
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

static bool REVERSE = false;

static const char* RESET = "\x1b[0m";
static const char* C_LINK = "\x1b[05;95m";
static const char* C_FILE = "\x1b[38;5;4m";
static const char* C_DIR = "\x1b[05;94m";
static const char* C_SIZE = "\x1b[05;96m";
static const char* C_TIME = "\x1b[05;93m";

struct Item {
    std::string name;
    struct stat st;   // followed (stat) metadata
    bool link;        // entry itself is a symlink
};

static std::string fsz(uint64_t sz) {
    if (sz == 0) return "0 B";
    static const char* units[] = {"", "K", "M", "G", "T"};
    int bitlen = 64 - __builtin_clzll(sz);
    int i = (bitlen - 1) / 10;
    if (i > 4) i = 4;
    return std::to_string(sz >> (10 * i)) + " " + units[i] + "B";
}

static uint64_t dir_size(const std::string& root) {
    uint64_t total = 0;
    std::vector<std::string> stack;
    stack.push_back(root);
    while (!stack.empty()) {
        std::string cur = std::move(stack.back());
        stack.pop_back();
        DIR* d = opendir(cur.c_str());
        if (!d) continue;
        while (dirent* e = readdir(d)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            std::string p = cur + "/" + e->d_name;
            struct stat st;
            if (lstat(p.c_str(), &st) != 0) continue;
            if (S_ISLNK(st.st_mode)) continue;
            if (S_ISDIR(st.st_mode)) {
                stack.push_back(std::move(p));
            } else if (S_ISREG(st.st_mode)) {
                total += static_cast<uint64_t>(st.st_size);
            }
        }
        closedir(d);
    }
    return total;
}

static std::string fmt_time(time_t t) {
    struct tm tm_buf;
    localtime_r(&t, &tm_buf);
    char buf[8];
    strftime(buf, sizeof buf, "%H:%M", &tm_buf);
    return buf;
}

// Mirrors Path.stem / Path.suffix behaviour for the common cases.
static void split_name(const std::string& name, std::string& stem, std::string& suffix) {
    size_t pos = name.rfind('.');
    if (pos == std::string::npos || pos == 0 || pos == name.size() - 1) {
        stem = name;
        suffix.clear();
    } else {
        stem = name.substr(0, pos);
        suffix = name.substr(pos);
    }
}

static std::string ljust(const std::string& s, size_t w) {
    return s.size() >= w ? s : s + std::string(w - s.size(), ' ');
}

static std::string rjust(const std::string& s, size_t w) {
    return s.size() >= w ? s : std::string(w - s.size(), ' ') + s;
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-r")) REVERSE = true;
    }

    DIR* d = opendir(".");
    if (!d) return 1;

    std::vector<Item> dirs, others;
    while (dirent* e = readdir(d)) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;

        struct stat lst;
        if (lstat(e->d_name, &lst) != 0) continue;
        struct stat st;
        if (stat(e->d_name, &st) != 0) continue;  // broken symlink or unreadable: skip

        Item it{e->d_name, st, S_ISLNK(lst.st_mode) != 0};
        if (S_ISDIR(st.st_mode)) dirs.push_back(std::move(it));
        else others.push_back(std::move(it));
    }
    closedir(d);

    if (REVERSE) {
        std::stable_sort(others.begin(), others.end(),
                         [](const Item& a, const Item& b) { return a.st.st_size > b.st.st_size; });
    } else {
        std::stable_sort(others.begin(), others.end(),
                         [](const Item& a, const Item& b) { return a.st.st_size < b.st.st_size; });
    }
    std::sort(dirs.begin(), dirs.end(),
              [](const Item& a, const Item& b) { return a.name < b.name; });

    std::string out;
    out.reserve((others.size() + dirs.size()) * 80);

    for (const Item& f : others) {
        std::string ctime = fmt_time(f.st.st_ctime);
        if (f.link) {
            out += C_LINK;
            out += ljust(f.name.substr(0, 24), 25);
            out += RESET;
            out += ' ';
        } else {
            std::string stem, suffix;
            split_name(f.name, stem, suffix);
            std::string label = stem.substr(0, 20) + suffix;
            uint64_t size = S_ISREG(f.st.st_mode) ? static_cast<uint64_t>(f.st.st_size) : 0;
            out += C_FILE;
            out += ljust(label, 25);
            out += RESET;
            out += ' ';
            out += C_SIZE;
            out += rjust(fsz(size), 9);
            out += RESET;
            out += ' ';
        }
        out += C_TIME;
        out += ctime;
        out += RESET;
        out += '\n';
    }

    for (const Item& dr : dirs) {
        std::string ctime = fmt_time(dr.st.st_ctime);
        out += C_DIR;
        out += ljust(dr.name.substr(0, 24), 25);
        out += RESET;
        out += ' ';
        out += C_SIZE;
        out += rjust(fsz(dir_size(dr.name)), 9);
        out += RESET;
        out += ' ';
        out += C_TIME;
        out += ctime;
        out += RESET;
        out += '\n';
    }

    fwrite(out.data(), 1, out.size(), stdout);
    return 0;
}
