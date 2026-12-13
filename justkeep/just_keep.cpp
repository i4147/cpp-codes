// cleanup.cpp
#include <dirent.h>
#include <glob.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_set>

namespace fs = std::filesystem;

static std::unordered_set<std::string> keep;       // paths matched by a pattern
static std::unordered_set<std::string> ancestors;  // directories leading to kept paths

static void print_help(const char* prog) {
    std::printf(
        "Usage: %s [--help] PATTERN [PATTERN ...]\n"
        "\n"
        "Deletes every file and directory under the current directory\n"
        "EXCEPT the ones matched by the given patterns.\n"
        "\n"
        "Patterns:\n"
        "  Standard shell-style globs (*, ?, [...]) are supported.\n"
        "  Examples:\n"
        "    *.txt          keep all .txt files in the current directory\n"
        "    test/*.py      keep .py files in test/ (other files in test/ are deleted)\n"
        "    docs           keep the whole docs/ directory and everything in it\n"
        "    src/           same as 'src'\n"
        "  Recursive '**' is not supported. Quote patterns so your shell\n"
        "  does not expand them before the program sees them.\n"
        "\n"
        "Behavior:\n"
        "  - Directories that contain kept items are preserved; only their\n"
        "    unmatched contents are removed.\n"
        "  - Symbolic links are removed as links; their targets are not touched.\n"
        "  - Deletion is permanent. There is no dry run and no undo.\n"
        "  - If this program lives in the current directory, include its\n"
        "    name in the patterns or it will delete itself.\n"
        "\n"
        "Examples:\n"
        "  %s \"*.txt\" \"test/*.py\"\n"
        "  %s build config.yaml\n"
        "\n"
        "Options:\n"
        "  -h, --help     Show this help message and exit\n",
        prog, prog, prog);
}

static std::string normalize(std::string p) {
    while (p.size() >= 2 && p.compare(0, 2, "./") == 0) p.erase(0, 2);
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

static void add_keep(const std::string& p) {
    keep.insert(p);
    std::size_t pos = p.rfind('/');
    while (pos != std::string::npos) {
        std::string dir = p.substr(0, pos);
        if (!ancestors.insert(dir).second) break;  // already registered up the chain
        pos = dir.rfind('/');
    }
}

// Recursively prunes everything under `rel` that is not kept.
static void prune(const std::string& rel) {
    DIR* dir = opendir(rel.empty() ? "." : rel.c_str());
    if (!dir) return;

    while (dirent* entry = readdir(dir)) {
        const char* name = entry->d_name;
        if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) continue;

        std::string child = rel.empty() ? std::string(name) : rel + "/" + name;

        if (keep.count(child)) continue;

        if (ancestors.count(child)) {
            struct stat st;
            if (lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) prune(child);
            continue;  // keep this directory itself
        }

        bool is_dir = entry->d_type == DT_DIR;
        if (entry->d_type == DT_UNKNOWN) {
            struct stat st;
            is_dir = lstat(child.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
        }

        if (is_dir) {
            std::error_code ec;
            fs::remove_all(child, ec);  // does not follow symlinks
        } else {
            unlink(child.c_str());
        }
    }
    closedir(dir);
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        print_help(argv[0]);
        return 1;
    }

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            print_help(argv[0]);
            return 0;
        }
    }

    for (int i = 1; i < argc; ++i) {
        glob_t g;
        int rc = glob(argv[i], 0, nullptr, &g);
        if (rc == 0) {
            for (std::size_t j = 0; j < g.gl_pathc; ++j) {
                add_keep(normalize(g.gl_pathv[j]));
            }
        } else if (rc == GLOB_NOMATCH) {
            std::fprintf(stderr, "warning: pattern matched nothing: %s\n", argv[i]);
        } else {
            std::fprintf(stderr, "error: glob failed for %s\n", argv[i]);
        }
        globfree(&g);
    }

    prune("");
    return 0;
}
