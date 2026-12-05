#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fcntl.h>
#include <pwd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {
struct Result {
    bool ok = false;
    std::string error;
};

void show_help(const char* name) {
    std::cout << "Usage: " << name << " [-j N|--jobs N] [--] [PATH ...]\n\n"
        << "Find .c and .cpp files and compile each one into ~/.cargo/bin/<stem>.\n"
        << "With no paths, search the current directory recursively.\n\n"
        << "Options:\n"
        << "  -j, --jobs N  Run up to N compilations at once (default: up to 4).\n"
        << "  -h, --help    Show this help.\n"
        << "  --            Treat remaining arguments as paths.\n\n"
        << "Examples:\n"
        << "  " << name << "                  Compile sources under the current directory.\n"
        << "  " << name << " main.cpp src     Compile a file and a source tree.\n"
        << "  " << name << " -j 2 ~/projects   Limit parallel compiler processes.\n\n"
        << "C files use clang -O2; C++ files use clang++ -std=c++17 -O3 -flto\n"
        << "-march=native -s, matching the original script. Each source is compiled\n"
        << "separately, not linked with other source files. Sources with the same\n"
        << "stem are all skipped to avoid overwriting each other. Successful builds\n"
        << "replace existing executables of the same name in ~/.cargo/bin. Failed\n"
        << "builds leave existing executables untouched. Directory symlinks are not\n"
        << "followed recursively; inaccessible entries may be skipped.\n";
}

bool source_suffix(const fs::path& p) {
    return p.extension() == ".c" || p.extension() == ".cpp";
}

void append_source(const fs::path& p, std::vector<fs::path>& found,
                   std::unordered_set<std::string>& seen) {
    std::error_code ec;
    if (!source_suffix(p) || !fs::is_regular_file(p, ec) || ec) return;
    fs::path real = fs::canonical(p, ec);
    if (!ec && seen.insert(real.string()).second) found.push_back(std::move(real));
}

std::vector<fs::path> collect_sources(const std::vector<std::string>& args) {
    std::vector<fs::path> found;
    std::unordered_set<std::string> seen;
    const auto roots = args.empty() ? std::vector<std::string>{"."} : args;
    for (const auto& arg : roots) {
        fs::path root(arg);
        std::error_code ec;
        if (fs::is_directory(root, ec)) {
            fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
            while (!ec && it != end) {
                append_source(it->path(), found, seen);
                it.increment(ec);
            }
            if (ec) std::cerr << "[SKIP] " << root.string() << ": " << ec.message() << '\n';
        } else if (fs::is_regular_file(root, ec) && source_suffix(root)) {
            append_source(root, found, seen);
        } else {
            std::cerr << "[SKIP] " << root.string() << ": not a directory or a .c/.cpp file\n";
        }
    }
    return found;
}

std::string system_error_text(int e) { return std::error_code(e, std::generic_category()).message(); }

Result compile_source(const fs::path& src, const fs::path& bin_dir) {
    const fs::path target = bin_dir / src.stem();
    // A unique file in the destination directory makes the final rename atomic
    // and avoids collisions or cross-filesystem moves between parallel builds.
    std::string pattern = (bin_dir / ".extz-XXXXXX").string();
    std::vector<char> temp(pattern.begin(), pattern.end());
    temp.push_back('\0');
    int temp_fd = mkstemp(temp.data());
    if (temp_fd < 0) return {false, "cannot create temporary output: " + system_error_text(errno)};
    close(temp_fd);
    const std::string temporary(temp.data());
    std::vector<std::string> args;
    if (src.extension() == ".c") args = {"clang", "-O2"};
    else args = {"clang++", "-std=c++17", "-O3", "-flto", "-march=native", "-s"};
    args.push_back(src.string());
    args.push_back("-o");
    args.push_back(temporary);
    std::vector<char*> argv;
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    int fds[2];
    if (pipe(fds) != 0) {
        int e = errno; unlink(temporary.c_str());
        return {false, "pipe: " + system_error_text(e)};
    }
    // Avoid keeping another worker's pipe open across exec.
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (devnull < 0) {
        int e = errno; close(fds[0]); close(fds[1]); unlink(temporary.c_str());
        return {false, "open /dev/null: " + system_error_text(e)};
    }
    pid_t pid = fork();
    if (pid == 0) {
        close(fds[0]);
        if (dup2(fds[1], STDERR_FILENO) < 0 || dup2(devnull, STDOUT_FILENO) < 0) _exit(126);
        close(fds[1]); close(devnull);
        execvp(argv[0], argv.data());
        const char message[] = "Could not execute compiler; make sure clang is installed and on PATH.\n";
        (void)write(STDERR_FILENO, message, sizeof(message) - 1);
        _exit(127);
    }
    int fork_error = errno;
    close(fds[1]); close(devnull);
    if (pid < 0) {
        close(fds[0]); unlink(temporary.c_str());
        return {false, "fork: " + system_error_text(fork_error)};
    }
    std::string errors;
    char buffer[8192];
    for (;;) {
        ssize_t n = read(fds[0], buffer, sizeof(buffer));
        if (n > 0) errors.append(buffer, static_cast<std::size_t>(n));
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
    close(fds[0]);
    int status = 0;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        if (errors.empty()) errors = waited < 0 ? "waitpid failed" : "compiler failed or was interrupted";
        unlink(temporary.c_str());
        return {false, errors};
    }
    if (rename(temporary.c_str(), target.c_str()) != 0) {
        int e = errno; unlink(temporary.c_str());
        return {false, "cannot install executable: " + system_error_text(e)};
    }
    return {true, {}};
}
} // namespace

int main(int argc, char** argv) {
    unsigned jobs = std::max(1u, std::min(4u, std::thread::hardware_concurrency()));
    std::vector<std::string> paths;
    bool options = true;
    for (int i = 1; i < argc; ++i) {
        std::string arg(argv[i]);
        if (options && arg == "--") { options = false; continue; }
        if (options && (arg == "-h" || arg == "--help")) { show_help(argv[0]); return 0; }
        if (options && (arg == "-j" || arg == "--jobs")) {
            if (++i >= argc) { std::cerr << "Missing job count.\n"; return 2; }
            std::string count(argv[i]);
            if (count.empty() || count.find_first_not_of("0123456789") != std::string::npos) {
                std::cerr << "Jobs must be a positive integer (1 to 1024).\n"; return 2;
            }
            try {
                unsigned long n = std::stoul(count);
                if (n < 1 || n > 1024) throw std::out_of_range("jobs");
                jobs = static_cast<unsigned>(n);
            } catch (const std::exception&) {
                std::cerr << "Jobs must be a positive integer (1 to 1024).\n"; return 2;
            }
        } else if (options && !arg.empty() && arg[0] == '-') {
            std::cerr << "Unknown option: " << arg << " (use -- before paths beginning with -)\n"; return 2;
        } else paths.push_back(std::move(arg));
    }
    auto sources = collect_sources(paths);
    if (sources.empty()) { std::cerr << "No .c or .cpp files found.\n"; return 1; }
    std::unordered_map<std::string, unsigned> counts;
    for (const auto& src : sources) ++counts[src.stem().string()];
    bool all_ok = true;
    std::vector<fs::path> selected;
    for (const auto& src : sources) {
        if (counts[src.stem().string()] > 1) {
            all_ok = false;
            std::cerr << "[FAIL] " << src.string() << ": another source has the same stem, output would clash\n";
        } else selected.push_back(src);
    }
    const char* home = std::getenv("HOME");
    if (!home || !*home) {
        const passwd* pw = getpwuid(getuid());
        if (pw) home = pw->pw_dir;
    }
    if (!home || !*home) { std::cerr << "Cannot determine home directory.\n"; return 1; }
    fs::path bin_dir = fs::path(home) / ".cargo" / "bin";
    if (!selected.empty()) {
        std::error_code ec;
        fs::create_directories(bin_dir, ec);
        if (ec) { std::cerr << "Cannot create " << bin_dir.string() << ": " << ec.message() << '\n'; return 1; }
    }
    std::vector<Result> results(selected.size());
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> workers;
    for (unsigned i = 0; i < jobs && i < selected.size(); ++i) {
        workers.emplace_back([&] {
            for (;;) {
                auto index = next.fetch_add(1);
                if (index >= selected.size()) break;
                results[index] = compile_source(selected[index], bin_dir);
            }
        });
    }
    for (auto& worker : workers) worker.join();
    for (std::size_t i = 0; i < selected.size(); ++i) {
        if (results[i].ok) {
            std::cout << "[OK]   " << selected[i].string() << " -> " << (bin_dir / selected[i].stem()).string() << '\n';
        } else {
            all_ok = false;
            std::cerr << "[FAIL] " << selected[i].string() << '\n' << results[i].error;
            if (results[i].error.empty() || results[i].error.back() != '\n') std::cerr << '\n';
        }
    }
    return all_ok ? 0 : 1;
}
