#include <iostream>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <sstream>
#include <set>

namespace fs = std::filesystem;

// Text file extensions to check
const std::set<std::string> TEXT_EXTENSIONS = {
    ".md", ".rst", ".txt", ".text", ".log", ".csv", ".tsv",
    ".json", ".xml", ".yaml", ".yml", ".toml", ".ini", ".cfg",
    ".conf", ".html", ".htm", ".css", ".js", ".ts", ".py",
    ".sh", ".bash", ".zsh", ".fish", ".c", ".h", ".cpp", ".hpp",
    ".cc", ".cxx", ".java", ".go", ".rs", ".rb", ".php", ".pl",
    ".lua", ".sql", ".tex", ".bib", ".org", ".adoc", ".asciidoc"
};

// Shebang extensions (scripts that should be executable)
const std::set<std::string> SCRIPT_EXTENSIONS = {
    ".sh", ".bash", ".zsh", ".fish", ".py", ".pl", ".rb", ".php"
};

std::vector<std::string> errors;
std::vector<std::string> malformed_files;
std::vector<std::string> path_executables;

// Get PATH directories
std::set<std::string> get_path_dirs() {
    std::set<std::string> dirs;
    const char* path_env = getenv("PATH");
    if (path_env) {
        std::string path_str(path_env);
        std::stringstream ss(path_str);
        std::string dir;
        while (std::getline(ss, dir, ':')) {
            if (!dir.empty()) {
                try {
                    fs::path p = fs::weakly_canonical(dir);
                    dirs.insert(p.string());
                } catch (...) {
                    dirs.insert(dir);
                }
            }
        }
    }
    return dirs;
}

bool is_in_path(const fs::path& file, const std::set<std::string>& path_dirs) {
    try {
        fs::path parent = fs::weakly_canonical(file.parent_path());
        return path_dirs.count(parent.string()) > 0;
    } catch (...) {
        return false;
    }
}

bool is_skipped_path(const fs::path& p) {
    std::string s = p.string();
    // Skip Android shared storage
    if (s.find("/sdcard") == 0 || s.find("/storage/emulated") == 0 ||
        s.find("/storage/shared") == 0 || s.find("/mnt/sdcard") == 0) {
        return true;
    }
    // Skip .git directories
    for (const auto& part : p) {
        if (part == ".git") return true;
    }
    return false;
}

bool is_binary_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    
    char buf[8192];
    f.read(buf, sizeof(buf));
    std::streamsize n = f.gcount();
    
    for (std::streamsize i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(buf[i]);
        if (c == 0) return true;  // NUL byte = binary
    }
    return false;
}

bool has_shebang(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    
    char buf[2];
    f.read(buf, 2);
    return f.gcount() == 2 && buf[0] == '#' && buf[1] == '!';
}

bool is_valid_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    
    char buf[8192];
    bool valid = true;
    while (f.read(buf, sizeof(buf)) || f.gcount() > 0) {
        std::streamsize n = f.gcount();
        for (std::streamsize i = 0; i < n; ++i) {
            unsigned char c = static_cast<unsigned char>(buf[i]);
            // NUL bytes indicate binary
            if (c == 0) return false;
        }
    }
    return valid;
}

// dos2unix conversion: replace \r\n with \n (and lone \r with \n)
bool dos2unix(const fs::path& p) {
    // Read entire file
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        errors.push_back("Cannot read: " + p.string());
        return false;
    }
    
    std::string content((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
    in.close();
    
    bool changed = false;
    std::string result;
    result.reserve(content.size());
    
    for (size_t i = 0; i < content.size(); ++i) {
        if (content[i] == '\r') {
            changed = true;
            if (i + 1 < content.size() && content[i + 1] == '\n') {
                result += '\n';
                ++i;
            } else {
                result += '\n';
            }
        } else {
            result += content[i];
        }
    }
    
    if (!changed) return false;
    
    // Write back preserving permissions
    struct stat st;
    if (stat(p.c_str(), &st) != 0) {
        errors.push_back("stat failed: " + p.string());
        return false;
    }
    
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) {
        errors.push_back("Cannot write: " + p.string());
        return false;
    }
    out.write(result.data(), result.size());
    out.close();
    
    // Restore original permissions
    chmod(p.c_str(), st.st_mode & 07777);
    return true;
}

void normalize_permissions(const fs::path& p, bool is_dir, bool executable = false) {
    struct stat st;
    if (lstat(p.c_str(), &st) != 0) {
        errors.push_back("lstat failed: " + p.string());
        return;
    }
    
    // Skip symlinks
    if (S_ISLNK(st.st_mode)) return;
    
    mode_t desired;
    if (is_dir) {
        desired = 0755;
    } else if (executable) {
        desired = 0755;
    } else {
        desired = 0644;
    }
    
    mode_t current = st.st_mode & 07777;
    if (current != desired) {
        if (chmod(p.c_str(), desired) != 0) {
            errors.push_back("chmod failed: " + p.string() + " (" + strerror(errno) + ")");
        }
    }
}

int main(int argc, char* argv[]) {
    fs::path root = (argc > 1) ? argv[1] : ".";
    
    try {
        root = fs::weakly_canonical(root);
    } catch (...) {}
    
    auto path_dirs = get_path_dirs();
    
    std::cout << "Scanning: " << root << "\n";
    std::cout << "PATH dirs: " << path_dirs.size() << "\n\n";
    
    std::error_code ec;
    
    // First pass: fix directories
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
            errors.push_back("Iterator error: " + ec.message());
            ec.clear();
            continue;
        }
        
        const fs::path& p = it->path();
        
        if (is_skipped_path(p)) {
            if (it->is_directory(ec)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        
        if (it->is_symlink(ec)) continue;
        
        if (it->is_directory(ec)) {
            normalize_permissions(p, true);
        }
    }
    
    // Second pass: process files
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
            errors.push_back("Iterator error: " + ec.message());
            ec.clear();
            continue;
        }
        
        const fs::path& p = it->path();
        
        if (is_skipped_path(p)) {
            if (it->is_directory(ec)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        
        if (it->is_symlink(ec)) continue;
        if (!it->is_regular_file(ec)) continue;
        
        try {
            bool binary = is_binary_file(p);
            bool in_path = is_in_path(p, path_dirs);
            
            std::string ext = p.extension().string();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
            
            // Check text-extension files for validity
            if (!binary && TEXT_EXTENSIONS.count(ext)) {
                if (!is_valid_text(p)) {
                    fs::path rel = fs::relative(p, root, ec);
                    if (ec) rel = p;
                    malformed_files.push_back(rel.string());
                }
            }
            
            // dos2unix for text files
            if (!binary) {
                dos2unix(p);
            }
            
            // Determine executable status
            bool should_exec = false;
            if (in_path) {
                should_exec = true;
                path_executables.push_back(p.string());
            } else if (!binary) {
                if (has_shebang(p)) {
                    should_exec = true;
                } else if (SCRIPT_EXTENSIONS.count(ext)) {
                    // Script extension but no shebang - still leave as 0644
                    should_exec = false;
                } else {
                    should_exec = false;
                }
            }
            
            normalize_permissions(p, false, should_exec);
            
        } catch (const std::exception& e) {
            errors.push_back("Exception on " + p.string() + ": " + e.what());
        }
    }
    
    // Write malformed files report
    if (!malformed_files.empty()) {
        std::ofstream rep("malformed_text_files.txt");
        if (rep) {
            for (const auto& f : malformed_files) {
                rep << f << "\n";
            }
            rep.close();
            std::cout << "Wrote " << malformed_files.size() 
                      << " malformed files to malformed_text_files.txt\n";
        } else {
            errors.push_back("Cannot write malformed_text_files.txt");
        }
    }
    
    // Report
    std::cout << "\n=== Summary ===\n";
    if (!path_executables.empty()) {
        std::cout << "Executables in PATH: " << path_executables.size() << "\n";
        for (const auto& f : path_executables) std::cout << "  " << f << "\n";
    }
    
    if (!malformed_files.empty()) {
        std::cout << "\nMalformed text-extension files (" << malformed_files.size() << "):\n";
        for (const auto& f : malformed_files) std::cout << "  " << f << "\n";
    }
    
    if (!errors.empty()) {
        std::cerr << "\n=== Errors (" << errors.size() << ") ===\n";
        for (const auto& e : errors) std::cerr << "  " << e << "\n";
        return 1;
    }
    
    std::cout << "\nDone.\n";
    return 0;
}