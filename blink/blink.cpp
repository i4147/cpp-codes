#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    std::ios::sync_with_stdio(false);

    bool dry_run = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-d") == 0) {
            dry_run = true;
            break;
        }
    }

    std::error_code ec;
    const fs::path root = fs::current_path(ec);
    if (ec) {
        std::cerr << "blink: cannot get current directory: " << ec.message() << '\n';
        return 1;
    }

    fs::recursive_directory_iterator it(
        root, fs::directory_options::skip_permission_denied, ec);
    if (ec) {
        std::cerr << "blink: cannot open directory: " << ec.message() << '\n';
        return 1;
    }

    std::string out;
    out.reserve(4096);

    const fs::recursive_directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }

        const fs::directory_entry& entry = *it;
        const fs::path& p = entry.path();

        if (p.filename() == ".git") {
            if (entry.is_directory(ec)) {
                it.disable_recursion_pending();
            }
            ec.clear();
            continue;
        }

        if (!entry.is_symlink(ec)) {
            ec.clear();
            continue;
        }
        ec.clear();

        // exists() follows the link, so false means the target is missing (broken link)
        if (fs::exists(p, ec)) {
            ec.clear();
            continue;
        }
        ec.clear();

        const std::string name = p.filename().string();
        if (dry_run) {
            out += " - ";
            out += name;
            out += " (rerun without -d to remove)\n";
        } else {
            fs::remove(p, ec);
            if (!ec) {
                out += " - ";
                out += name;
                out += " removed.\n";
            } else {
                std::cerr << "blink: failed to remove " << name << ": " << ec.message() << '\n';
                ec.clear();
            }
        }
    }

    std::cout << out;
    return 0;
}
