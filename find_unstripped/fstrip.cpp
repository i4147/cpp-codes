#include <iostream>
#include <filesystem>
#include <string>
#include <vector>
#include <fstream>
#include <cstring>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>

namespace fs = std::filesystem;

#define RESET   "\033[0m"
#define RED     "\033[31m"
#define GREEN   "\033[32m"
#define YELLOW  "\033[33m"
#define BLUE    "\033[34m"
#define BOLD    "\033[1m"

static void print_help(const char* prog) {
    std::cout << BOLD << "Usage: " << prog << " [OPTIONS] [DIR]\n\n" << RESET;
    std::cout << "Finds unstripped binaries and shared objects (.so) in DIR\n";
    std::cout << "(default: current directory) and optionally strips them.\n\n";

    std::cout << BOLD << "Options:\n" << RESET;
    std::cout << "  -s, --strip    Strip the found files in place\n";
    std::cout << "  -h, --help     Show this help message and exit\n";
    std::cout << "  -V, --version  Show version information\n\n";

    std::cout << BOLD << "Examples:\n" << RESET;
    std::cout << "  " << prog << "              # List unstripped files in '.'\n";
    std::cout << "  " << prog << " -s           # Strip all unstripped files in '.'\n";
    std::cout << "  " << prog << " -s /opt/bin  # Strip in /opt/bin\n\n";

    std::cout << BOLD << "Detection:\n" << RESET;
    std::cout << "  - ELF files are checked for the SHT_SYMTAB section\n";
    std::cout << "    (presence of a symbol table => not stripped).\n";
    std::cout << "  - Shared objects (.so, .so.*) that are actually scripts are skipped.\n";
    std::cout << "  - Only regular files are considered; symlinks are followed.\n\n";

    std::cout << BOLD << "Requirements:\n" << RESET;
    std::cout << "  'strip' must be in PATH (binutils). Install on Termux via:\n";
    std::cout << "    pkg install binutils\n";
}

static void print_version() {
    std::cout << "finderstrip 1.0.0\n";
}

// Return true if the file is an ELF and has a .symtab section (=> unstripped).
// Also returns whether it's a shared object via is_so.
static bool is_unstripped_elf(const fs::path& p, bool& is_so, std::string& err) {
    std::ifstream f(p, std::ios::binary);
    if (!f) { err = "cannot open"; return false; }

    unsigned char ident[16];
    f.read(reinterpret_cast<char*>(ident), 16);
    if (f.gcount() != 16) return false;

    // ELF magic
    if (!(ident[0] == 0x7f && ident[1] == 'E' && ident[2] == 'L' && ident[3] == 'F'))
        return false;

    bool is64 = (ident[4] == 2);
    bool le   = (ident[5] == 1);
    if (!le) { err = "big-endian ELF not supported"; return false; }

    if (is64) {
        // e_shoff at offset 0x28 (8 bytes), e_shentsize 0x3A (2), e_shnum 0x3C (2)
        f.seekg(0x28);
        uint64_t e_shoff = 0;
        f.read(reinterpret_cast<char*>(&e_shoff), 8);
        f.seekg(0x3A);
        uint16_t e_shentsize = 0, e_shnum = 0;
        f.read(reinterpret_cast<char*>(&e_shentsize), 2);
        f.read(reinterpret_cast<char*>(&e_shnum), 2);
        if (!f || e_shoff == 0 || e_shnum == 0) return false;

        f.seekg(e_shoff);
        for (uint16_t i = 0; i < e_shnum; ++i) {
            // sh_type at offset 4 in Elf64_Shdr (4 bytes)
            f.seekg(static_cast<std::streamoff>(e_shoff) + i * e_shentsize + 4);
            uint32_t sh_type = 0;
            f.read(reinterpret_cast<char*>(&sh_type), 4);
            if (!f) break;
            if (sh_type == 2) { // SHT_SYMTAB
                // Check e_type at offset 0x10 (2 bytes) for ET_DYN (3) = shared obj
                f.seekg(0x10);
                uint16_t e_type = 0;
                f.read(reinterpret_cast<char*>(&e_type), 2);
                is_so = (e_type == 3);
                return true;
            }
        }
    } else {
        // ELF32: e_shoff 0x20 (4), e_shentsize 0x2E (2), e_shnum 0x30 (2)
        f.seekg(0x20);
        uint32_t e_shoff = 0;
        f.read(reinterpret_cast<char*>(&e_shoff), 4);
        f.seekg(0x2E);
        uint16_t e_shentsize = 0, e_shnum = 0;
        f.read(reinterpret_cast<char*>(&e_shentsize), 2);
        f.read(reinterpret_cast<char*>(&e_shnum), 2);
        if (!f || e_shoff == 0 || e_shnum == 0) return false;

        for (uint16_t i = 0; i < e_shnum; ++i) {
            f.seekg(static_cast<std::streamoff>(e_shoff) + i * e_shentsize + 4);
            uint32_t sh_type = 0;
            f.read(reinterpret_cast<char*>(&sh_type), 4);
            if (!f) break;
            if (sh_type == 2) {
                f.seekg(0x10);
                uint16_t e_type = 0;
                f.read(reinterpret_cast<char*>(&e_type), 2);
                is_so = (e_type == 3);
                return true;
            }
        }
    }
    return false;
}

static bool is_so_name(const fs::path& p) {
    std::string n = p.filename().string();
    if (n.size() >= 3 && n.compare(n.size()-3, 3, ".so") == 0) return true;
    // .so.X or .so.X.Y ...
    auto pos = n.find(".so.");
    return pos != std::string::npos;
}

// Returns: 0 = ok stripped, non-zero = error. err filled on failure.
static int run_strip(const fs::path& p, std::string& err) {
    pid_t pid = fork();
    if (pid < 0) { err = "fork failed"; return -1; }
    if (pid == 0) {
        // child: exec strip, silence stdout, keep stderr
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            close(devnull);
        }
        execlp("strip", "strip", p.c_str(), (char*)nullptr);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) { err = "waitpid failed"; return -1; }
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);
        if (code == 127) { err = "'strip' not found in PATH"; return -1; }
        if (code != 0)  { err = "strip exited with code " + std::to_string(code); return -1; }
        return 0;
    }
    if (WIFSIGNALED(status)) {
        err = "strip killed by signal " + std::to_string(WTERMSIG(status));
        return -1;
    }
    err = "strip terminated abnormally";
    return -1;
}

int main(int argc, char** argv) {
    bool do_strip = false;
    fs::path root = ".";

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_help(argv[0]); return 0; }
        else if (a == "-V" || a == "--version") { print_version(); return 0; }
        else if (a == "-s" || a == "--strip") do_strip = true;
        else if (!a.empty() && a[0] == '-') {
            std::cerr << RED << "Unknown option: " << a << RESET << "\n";
            std::cerr << "Try '" << argv[0] << " --help' for more information.\n";
            return 1;
        } else {
            root = a;
        }
    }

    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
        std::cerr << RED << "Not a directory: " << root << RESET << "\n";
        return 1;
    }

    size_t found = 0, stripped = 0, errors = 0;

    for (auto it = fs::recursive_directory_iterator(
             root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) { ec.clear(); continue; }
        const fs::path& p = it->path();

        std::error_code fec;
        if (!it->is_regular_file(fec)) continue;

        // Only look at executables and .so-named files (cheap pre-filter)
        struct stat st;
        if (stat(p.c_str(), &st) != 0) continue;
        bool executable = (st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
        bool so_named   = is_so_name(p);
        if (!executable && !so_named) continue;

        bool is_so = false;
        std::string err;
        if (!is_unstripped_elf(p, is_so, err)) {
            if (!err.empty()) {
                std::cerr << RED << "Error (" << p << "): " << err << RESET << "\n";
                ++errors;
            }
            continue;
        }

        ++found;
        std::cout << (is_so ? "[.so] " : "[bin] ") << GREEN << p.string() << RESET << "\n";

        if (do_strip) {
            std::string serr;
            if (run_strip(p, serr) == 0) {
                ++stripped;
                std::cout << "      -> " << BLUE << "stripped" << RESET << "\n";
            } else {
                ++errors;
                std::cerr << RED << "Error stripping " << p << ": " << serr << RESET << "\n";
            }
        }
    }

    std::cout << "\n" << BOLD << "Summary:" << RESET
              << " found=" << found
              << " stripped=" << stripped
              << " errors=" << errors << "\n";

    return errors ? 1 : 0;
}