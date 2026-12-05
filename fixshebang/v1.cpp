#include <iostream>
#include <filesystem>
#include <string>
#include <vector>
#include <fstream>
#include <algorithm>

namespace fs = std::filesystem;

const std::string PY_SHEBANG = "#!/data/data/com.termux/files/usr/bin/env python";
const std::string BASH_SHEBANG = "#!/data/data/com.termux/files/usr/bin/bash";
const std::string ZSH_SHEBANG = "#!/data/data/com.termux/files/usr/bin/zsh";

void print_help() {
    std::cout << "Termux Bin Optimizer & Shebang Checker\n\n"
              << "Usage: binopt [options]\n\n"
              << "Options:\n"
              << "  --help     Show this help message\n\n"
              << "Functionality:\n"
              << "  1. Symlinks: Creates extensionless symlinks for .py and .zsh files\n"
              << "     in ~/bin, ~/.local/bin, and ~/bashbin.\n"
              << "  2. Shebang Audit: Scans these directories recursively to ensure:\n"
              << "     - .py files start with: " << PY_SHEBANG << "\n"
              << "     - .sh files start with: " << BASH_SHEBANG << "\n"
              << "     - .zsh files start with: " << ZSH_SHEBANG << "\n"
              << "     - Reports files with missing, incorrect, or multiple shebangs.\n\n"
              << "Example:\n"
              << "  ./binopt         # Run the optimization and audit\n";
}

void check_shebangs(const fs::path& dir) {
    if (!fs::exists(dir)) return;
    for (const auto& entry : fs::recursive_directory_iterator(dir)) {
        if (!entry.is_regular_file()) continue;
        
        fs::path path = entry.path();
        std::string ext = path.extension().string();
        
        if (ext == ".py" || ext == ".sh" || ext == ".zsh") {
            std::ifstream file(path);
            std::string line;
            int shebang_count = 0;
            bool match = false;

            if (std::getline(file, line)) {
                if (line.find("#!") == 0) {
                    shebang_count++;
                    if ((ext == ".py" && line == PY_SHEBANG) ||
                        (ext == ".sh" && line == BASH_SHEBANG) ||
                        (ext == ".zsh" && line == ZSH_SHEBANG)) {
                        match = true;
                    }
                }
                // Check second line for double shebang
                if (std::getline(file, line)) {
                    if (line.find("#!") == 0) shebang_count++;
                }
            }

            if (shebang_count > 1) {
                std::cerr << "[ERROR] Multiple shebangs found: " << path << "\n";
            } else if (shebang_count == 0) {
                std::cerr << "[WARN] Missing shebang: " << path << "\n";
            } else if (!match) {
                std::cerr << "[ERROR] Shebang mismatch in " << path << "\n";
            }
        }
    }
}

void process_dir(const fs::path& cwd, const std::string& ext) {
    if (!fs::exists(cwd)) return;
    for (const auto& entry : fs::directory_iterator(cwd)) {
        if (entry.path().extension() == ext) {
            fs::path target = entry.path();
            fs::path link = target.parent_path() / target.stem();

            if (fs::exists(link)) {
                if (!fs::is_symlink(link)) {
                    fs::remove(link);
                } else {
                    continue;
                }
            }
            
            try {
                fs::create_symlink(target, link);
                std::cout << "Created: " << link.filename() << " -> " << target.filename() << "\n";
            } catch (const fs::filesystem_error& e) {
                std::cerr << "Error creating symlink: " << e.what() << "\n";
            }
        }
    }
}

int main(int argc, char* argv[]) {
    if (argc > 1 && std::string(argv[1]) == "--help") {
        print_help();
        return 0;
    }

    std::string home = std::getenv("HOME");
    fs::path bashbin = home + "/bashbin";
    fs::path bin = home + "/bin";
    fs::path lobin = home + "/.local/bin";

    std::cout << "--- Optimizing Symlinks ---\n";
    process_dir(bashbin, ".zsh");
    process_dir(bin, ".py");
    process_dir(lobin, ".py");

    std::cout << "\n--- Auditing Shebangs ---\n";
    check_shebangs(bashbin);
    check_shebangs(bin);
    check_shebangs(lobin);

    return 0;
}
