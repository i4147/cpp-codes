// count_files.cpp
// Build: g++ -std=c++17 -O2 -pthread -o count_files count_files.cpp

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <queue>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    fs::path root = (argc > 1) ? fs::path(argv[1]) : fs::path(".");
    std::error_code ec;

    if (!fs::exists(root, ec)) {
        std::cerr << "error: " << root << " does not exist\n";
        return 1;
    }

    // Starting point is a symlink or a ".git" dir -> nothing to count.
    auto sst = fs::symlink_status(root, ec);
    if (!ec && fs::is_symlink(sst)) {
        std::cout << 0 << "\n";
        return 0;
    }
    if (root.filename() == ".git") {
        std::cout << 0 << "\n";
        return 0;
    }

    root = fs::absolute(root, ec);

    // Starting point is a regular file: count it once.
    if (fs::is_regular_file(root, ec)) {
        std::cout << 1 << "\n";
        return 0;
    }

    std::queue<fs::path> q;
    q.push(root);

    std::mutex mtx;
    std::condition_variable cv;
    std::uint64_t total = 0;     // guarded by mtx
    std::size_t active = 1;      // dirs queued or being scanned (guarded by mtx)

    unsigned hw = std::thread::hardware_concurrency();
    if (hw == 0) hw = 4;

    auto worker = [&]() {
        while (true) {
            fs::path dir;
            {
                std::unique_lock<std::mutex> lk(mtx);
                cv.wait(lk, [&] { return active == 0 || !q.empty(); });
                if (active == 0) return;
                dir = std::move(q.front());
                q.pop();
            }

            std::uint64_t files = 0;
            std::vector<fs::path> subs;

            std::error_code wec;
            fs::directory_iterator it(
                dir, fs::directory_options::skip_permission_denied, wec);

            if (!wec) {
                fs::directory_iterator end;
                while (it != end) {
                    const auto& entry = *it;

                    std::error_code sec;
                    auto st = entry.symlink_status(sec);
                    if (!sec) {
                        if (fs::is_symlink(st)) {
                            // skip
                        } else if (fs::is_directory(st)) {
                            if (entry.path().filename() != ".git")
                                subs.push_back(entry.path());
                        } else if (fs::is_regular_file(st)) {
                            ++files;
                        }
                    }

                    it.increment(wec);
                    if (wec) break;   // unreadable entry mid-iteration
                }
            }

            {
                std::lock_guard<std::mutex> lk(mtx);
                total += files;
                active += subs.size();          // new work added
                for (auto& s : subs) q.push(std::move(s));
                --active;                       // current dir done
            }
            cv.notify_all();
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(hw);
    for (unsigned i = 0; i < hw; ++i) threads.emplace_back(worker);
    for (auto& t : threads) t.join();

    std::cout << total << "\n";
    return 0;
}