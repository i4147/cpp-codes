// print_path.cpp
// Build (Termux):
//   pkg install clang
//   clang++ -O2 -std=c++17 -o print_path print_path.cpp

#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

int main() {
    const char* env = std::getenv("PATH");
    std::string_view path = env ? std::string_view(env) : std::string_view("");

    // Split on ':' exactly like Python's str.split(":").
    // An empty string still yields one (empty) token, matching Python.
    if (path.empty()) {
        std::cout << '\n';
        return 0;
    }

    size_t start = 0;
    while (true) {
        size_t colon = path.find(':', start);
        if (colon == std::string_view::npos) {
            std::cout.write(path.data() + start,
                            static_cast<std::streamsize>(path.size() - start));
            std::cout << '\n';
            break;
        }
        std::cout.write(path.data() + start,
                        static_cast<std::streamsize>(colon - start));
        std::cout << '\n';
        start = colon + 1;
    }
    return 0;
}
