// binkit.cpp - C++ port of binkit.py, optimized for Termux (clang/libc++).
// No std::regex at all: libc++ lacks dotall and regex is slow anyway.
// Build: clang++ -O2 -std=c++20 binkit.cpp -o binkit   (or -std=c++17)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <map>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <optional>

#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>

namespace fs = std::filesystem;

static const char* TERMUX_BIN = "/data/data/com.termux/files/usr/bin";
static const size_t SNIFF_BYTES = 1024;
static const char* RC_BEGIN = "# >>> binkit PATH >>>";
static const char* RC_END   = "# <<< binkit PATH <<<";

static const std::vector<std::string> SKIP_DIRS = {
    ".git", "__pycache__", ".venv", "venv", "node_modules"
};
// Priority order when e.g. foo.py and foo.sh both exist.
static const std::vector<std::string> LINK_EXTS = { ".py", ".zsh", ".sh", ".rb", ".pl" };

struct Counts {
    long blink = 0, csym = 0, shebang = 0, chmod = 0, rc = 0, errors = 0;
};

struct Options {
    bool dry_run = false, check = false, flat = false, replace_files = false;
    bool backup = false, validate = false, fix_dedup = false;
    std::string assume;                       // "", "python", "sh", ...
    std::vector<std::string> extensions;      // normalized: ".py"
    std::vector<std::string> exclude;         // glob patterns
    fs::path rc_file, alias_file, func_file;
    std::string log_level = "INFO";
};

struct State {
    const Options& opt;
    Counts counts;
    std::set<fs::path> visited;
    std::set<fs::path> chmod_seen;
    std::set<fs::path> new_shebangs;
    // command name -> executables in PATH priority order
    std::unordered_map<std::string, std::vector<fs::path>> executables;

    explicit State(const Options& o) : opt(o) {}

    void error(const fs::path& p, const std::string& detail) {
        counts.errors++;
        fprintf(stderr, "ERROR     %s: %s\n", p.c_str(), detail.c_str());
    }
    void change(const char* key, long& counter, const std::string& msg) {
        counter++;
        printf("%s%s\n", opt.dry_run ? "[dry-run] " : "", msg.c_str());
        (void)key;
    }
};

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------

static std::string read_file(const fs::path& p, bool* ok = nullptr) {
    std::ifstream f(p, std::ios::binary);
    if (!f) { if (ok) *ok = false; return ""; }
    std::ostringstream ss; ss << f.rdbuf();
    if (ok) *ok = true;
    return ss.str();
}

static bool file_exists(const fs::path& p) {
    struct stat st; return ::stat(p.c_str(), &st) == 0;
}

static bool is_dir(const fs::path& p) {
    struct stat st; return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static mode_t file_mode(const fs::path& p) {
    struct stat st;
    return ::stat(p.c_str(), &st) == 0 ? st.st_mode : 0;
}

static void atomic_write(const fs::path& path, const std::string& text, mode_t mode) {
    fs::path tmp = path.parent_path() / ("." + path.filename().string() + ".tmp");
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) throw std::runtime_error(std::string("open: ") + strerror(errno));
    size_t off = 0;
    while (off < text.size()) {
        ssize_t n = ::write(fd, text.data() + off, text.size() - off);
        if (n <= 0) { ::close(fd); ::unlink(tmp.c_str()); throw std::runtime_error("write failed"); }
        off += (size_t)n;
    }
    ::close(fd);
    ::chmod(tmp.c_str(), mode);
    if (::rename(tmp.c_str(), path.c_str()) != 0) {
        ::unlink(tmp.c_str());
        throw std::runtime_error(std::string("rename: ") + strerror(errno));
    }
}

static bool is_binary(const fs::path& p, bool& utf8_tail_cut) {
    utf8_tail_cut = false;
    std::ifstream f(p, std::ios::binary);
    if (!f) return true;
    std::string s(SNIFF_BYTES, '\0');
    f.read(s.data(), SNIFF_BYTES);
    s.resize((size_t)f.gcount());
    if (s.find('\0') != std::string::npos) return true;
    // cheap UTF-8 validity check (like sample.decode("utf-8"))
    size_t i = 0, bad_start = std::string::npos;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (len == 0 || i + len > s.size()) { if (bad_start == std::string::npos) bad_start = i; i++; continue; }
        bool ok = true;
        for (size_t j = 1; j < len; j++)
            if (((unsigned char)s[i + j] & 0xC0) != 0x80) { ok = false; break; }
        if (!ok && bad_start == std::string::npos) bad_start = i;
        i += len;
    }
    if (bad_start != std::string::npos) { utf8_tail_cut = bad_start < s.size(); return false; }
    return false;
}

// minimal glob matcher supporting *, ?, and literal chars (enough for --exclude)
static bool glob_match(const std::string& pat, const std::string& s) {
    size_t p = 0, st = 0, star = std::string::npos, ss = 0;
    while (p < s.size()) {
        if (pat[p] == '*') { star = p++; ss = st; }
        else if (pat[p] == '?' || pat[p] == s[st]) { p++; st++; }
        else if (star != std::string::npos) { st = ++ss; p = star + 1; }
        else return false;
    }
    while (p < pat.size() && pat[p] == '*') p++;
    return p == pat.size();
}

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static bool starts_with(const std::string& s, const char* pre) {
    size_t n = strlen(pre);
    return s.size() >= n && s.compare(0, n, pre) == 0;
}
static bool contains_word(const std::string& s, const char* w) {
    // substring search with word-ish boundaries (alnum/_/- allowed inside)
    std::string t(w);
    size_t pos = 0;
    auto wordc = [](char c) { return isalnum((unsigned char)c) || c == '_' || c == '.'; };
    while ((pos = s.find(t, pos)) != std::string::npos) {
        bool lb = pos == 0 || !wordc(s[pos - 1]);
        size_t e = pos + t.size();
        bool rb = e >= s.size() || !wordc(s[e]);
        if (lb && rb) return true;
        pos = e;
    }
    return false;
}

// ---------------------------------------------------------------------------
// SHA-256 (for shadowed-command comparison)
// ---------------------------------------------------------------------------

struct SHA256 {
    uint32_t h[8]; uint64_t len = 0; unsigned char buf[64]; size_t bl = 0;
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    SHA256() {
        static const uint32_t init[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
                                         0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
        memcpy(h, init, sizeof(h));
    }
    void block(const unsigned char* p) {
        static const uint32_t k[64] = {
            0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
            0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
            0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
            0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
            0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
            0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
            0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
            0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
        uint32_t w[64], a,b,c,d,e,f,g,hh;
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)p[i*4]<<24 | (uint32_t)p[i*4+1]<<16 | (uint32_t)p[i*4+2]<<8 | p[i*4+3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i-15],7) ^ rotr(w[i-15],18) ^ (w[i-15]>>3);
            uint32_t s1 = rotr(w[i-2],17) ^ rotr(w[i-2],19) ^ (w[i-2]>>10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        memcpy(&a,&h[0],4); memcpy(&b,&h[1],4); memcpy(&c,&h[2],4); memcpy(&d,&h[3],4);
        memcpy(&e,&h[4],4); memcpy(&f,&h[5],4); memcpy(&g,&h[6],4); memcpy(&hh,&h[7],4);
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = hh + (rotr(e,6)^rotr(e,11)^rotr(e,25)) + ((e&f)^(~e&g)) + k[i] + w[i];
            uint32_t t2 = (rotr(a,2)^rotr(a,13)^rotr(a,22)) + ((a&b)^(a&c)^(b&c));
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    void update(const void* data, size_t n) {
        const unsigned char* p = (const unsigned char*)data;
        len += n;
        while (n) {
            size_t take = std::min(n, (size_t)64 - bl);
            memcpy(buf + bl, p, take); bl += take; p += take; n -= take;
            if (bl == 64) { block(buf); bl = 0; }
        }
    }
    std::string hex() {
        unsigned char pad = 0x80;
        uint64_t bits = len * 8;
        update(&pad, 1); unsigned char z = 0;
        while (bl != 56) update(&z, 1);
        unsigned char b8[8];
        for (int i = 0; i < 8; i++) b8[i] = (unsigned char)(bits >> (56 - 8*i));
        // update() increments len; harmless, we already saved bits
        bl = 56; update(b8, 8); bl = 64; block(buf); bl = 0;
        char out[65];
        for (int i = 0; i < 8; i++) snprintf(out + i*8, 9, "%08x", h[i]);
        return std::string(out, 64);
    }
};

static std::string file_hash(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return "";
    SHA256 s; char buf[65536];
    while (f.read(buf, sizeof(buf)) || f.gcount())
        s.update(buf, (size_t)f.gcount());
    return s.hex();
}

// ---------------------------------------------------------------------------
// language handling
// ---------------------------------------------------------------------------

struct Language {
    const char* name;
    std::string shebang;
    // detector: returns true if a first line (#!...) belongs to this language
    bool (*detect)(const std::string& first_line);
};

static bool det_python(const std::string& l) { return contains_word(l, "python"); }
static bool det_zsh(const std::string& l)    { return contains_word(l, "zsh"); }
static bool det_sh(const std::string& l) {
    return contains_word(l, "sh") || contains_word(l, "bash")
        || contains_word(l, "dash") || contains_word(l, "ksh");
}
static bool det_ruby(const std::string& l)   { return contains_word(l, "ruby"); }
static bool det_perl(const std::string& l)   { return contains_word(l, "perl"); }

static const std::map<std::string, Language> LANGUAGES = {
    {".py",  {"python", std::string("#!") + TERMUX_BIN + "/env python", det_python}},
    {".zsh", {"zsh",    std::string("#!") + TERMUX_BIN + "/zsh",        det_zsh}},
    {".sh",  {"sh",     std::string("#!") + TERMUX_BIN + "/sh",         det_sh}},
    {".rb",  {"ruby",   std::string("#!") + TERMUX_BIN + "/env ruby",   det_ruby}},
    {".pl",  {"perl",   std::string("#!") + TERMUX_BIN + "/env perl",   det_perl}},
};

static const std::map<std::string, std::string> ASSUME_TO_SUFFIX = {
    {"python", ".py"}, {"sh", ".sh"}, {"zsh", ".zsh"}, {"ruby", ".rb"}, {"perl", ".pl"},
};

static std::string target_shebang(const Language& lang, const std::string& first_line) {
    // keep bash/dash/ksh scripts on their own interpreter instead of sh
    if (std::string(lang.name) == "sh") {
        for (const char* w : {"bash", "dash", "ksh"})
            if (contains_word(first_line, w))
                return std::string("#!") + TERMUX_BIN + "/" + w;
    }
    return lang.shebang;
}

static bool python_parses(const std::string& text) {
    // validate with the interpreter's own compiler (fast, no libcst dependency)
    const char* py = getenv("PYTHON"); std::string cmd = py ? py : "python";
    cmd += " -c 'import sys; compile(sys.stdin.read(), \"<binkit>\", \"exec\")'";
    FILE* fp = ::popen(cmd.c_str(), "w");
    if (!fp) return true; // no python available: assume ok
    fwrite(text.data(), 1, text.size(), fp);
    int rc = ::pclose(fp);
    return rc == 0;
}

// heuristic equivalent of PY_INDICATORS multiline regex
static bool looks_like_python(const std::string& text) {
    std::istringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        std::string t = line.substr(a);
        if (starts_with(t, "import ") && !t.empty()) return true;
        if (starts_with(t, "from ") && t.find(" import ") != std::string::npos) return true;
        if (starts_with(t, "def ") || starts_with(t, "class ")) return true;
        if (starts_with(t, "if __name__") && t.find("==") != std::string::npos) return true;
        if (!t.empty() && t[0] == '@') return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// shebang fixing
// ---------------------------------------------------------------------------

static void fix_shebang(const fs::path& path, State& st) {
    std::string suffix = path.extension().string();
    std::transform(suffix.begin(), suffix.end(), suffix.begin(), ::tolower);
    if (!st.opt.extensions.empty() &&
        std::find(st.opt.extensions.begin(), st.opt.extensions.end(), suffix) == st.opt.extensions.end())
        return;
    for (const auto& pat : st.opt.exclude)
        if (glob_match(pat, path.filename().string()) || glob_match(pat, path.string()))
            return;
    auto lit = LANGUAGES.find(suffix);
    if (!suffix.empty() && lit == LANGUAGES.end()) return;

    bool tail;
    if (is_binary(path, tail)) return;
    std::string text = read_file(path);
    if (text.empty() && !file_exists(path)) { st.error(path, "unreadable"); return; }

    size_t nl = text.find('\n');
    std::string head = nl == std::string::npos ? text : text.substr(0, nl);
    std::string body = nl == std::string::npos ? "" : text.substr(nl + 1);
    if (!head.empty() && head.back() == '\r') head.pop_back();
    bool has_shebang = starts_with(head, "#!");

    const Language* lang = nullptr;
    if (!suffix.empty()) lang = &lit->second;
    else if (has_shebang) {
        for (const auto& [_, L] : LANGUAGES) if (L.detect(head)) { lang = &L; break; }
    } else if (!st.opt.assume.empty()) {
        lang = &LANGUAGES.at(ASSUME_TO_SUFFIX.at(st.opt.assume));
    } else if (looks_like_python(text) && python_parses(text)) {
        lang = &LANGUAGES.at(".py");
    }
    if (!lang) return;

    std::string status, new_text;
    if (has_shebang) {
        if (!lang->detect(head)) return;
        std::string wanted = target_shebang(*lang, head);
        if (head == wanted) return;
        status = "updated"; new_text = wanted + "\n" + body;
    } else {
        if (trim(text).empty() || path.filename() == "__init__.py") return;
        status = "added"; new_text = lang->shebang + "\n" + text;
    }

    if (std::string(lang->name) == "python" && st.opt.validate && !python_parses(new_text)) {
        st.error(path, "Python validation failed; left unchanged");
        return;
    }
    if (st.opt.backup) {
        std::error_code ec;
        fs::copy_file(path, path.string() + ".bak", fs::copy_options::overwrite_existing, ec);
        if (ec) st.error(path, ec.message());
    }
    if (!st.opt.dry_run) {
        try {
            atomic_write(path, new_text, file_mode(path) & 07777);
        } catch (const std::exception& e) { st.error(path, e.what()); return; }
    }
    st.new_shebangs.insert(fs::canonical(path));
    st.change("shebang", st.counts.shebang,
              "shebang " + status + ": " + path.string());
}

// ---------------------------------------------------------------------------
// exec / blink / csym
// ---------------------------------------------------------------------------

static bool make_executable(const fs::path& path, State& st) {
    try {
        fs::path target = fs::canonical(path);
        if (!file_exists(target)) return false;
        if (::access(target.c_str(), X_OK) == 0) return true;
        std::ifstream f(target, std::ios::binary);
        char magic[2] = {0, 0};
        f.read(magic, 2);
        bool fresh = false;
        if (st.new_shebangs.count(target)) fresh = true;
        if (!(f.gcount() == 2 && magic[0] == '#' && magic[1] == '!') && !fresh) return false;
        if (st.chmod_seen.count(target)) return true;
        if (!st.opt.dry_run) {
            mode_t mode = file_mode(target);
            ::chmod(target.c_str(), mode | ((mode & 0444) >> 2));
        }
        st.chmod_seen.insert(target);
        st.change("chmod", st.counts.chmod, "made executable: " + target.string());
        return true;
    } catch (const std::exception& e) {
        st.error(path, e.what());
        return false;
    }
}

static bool remove_if_broken(const fs::path& path, State& st) {
    std::error_code ec;
    if (!fs::is_symlink(path, ec) || fs::exists(path, ec)) return false;
    if (!st.opt.dry_run) {
        if (!fs::remove(path, ec)) { st.error(path, ec.message()); return false; }
    }
    st.change("blink", st.counts.blink, "removed broken link: " + path.string());
    return true;
}

static std::vector<fs::path> make_links(const fs::path& dir,
                                        const std::vector<fs::path>& files,
                                        const std::set<fs::path>& removed,
                                        State& st) {
    std::vector<std::pair<int, fs::path>> scripts;
    for (const auto& f : files) {
        std::string sfx = f.extension().string();
        auto it = std::find(LINK_EXTS.begin(), LINK_EXTS.end(), sfx);
        if (it == LINK_EXTS.end()) continue;
        std::string name = f.filename().string();
        if (!name.empty() && (name[0] == '.' || name.rfind("__", 0) == 0)) continue;
        scripts.push_back({(int)(it - LINK_EXTS.begin()), f});
    }
    std::sort(scripts.begin(), scripts.end(), [](auto& a, auto& b) {
        if (a.first != b.first) return a.first < b.first;
        return a.second.filename() < b.second.filename();
    });

    std::vector<fs::path> created;
    std::map<fs::path, fs::path> made;
    for (auto& [_, script] : scripts) {
        fs::path link = dir / script.stem();
        auto dup = made.find(link);
        if (dup != made.end()) {
            fprintf(stderr, "WARNING   %s already linked to %s; not linking %s\n",
                    link.c_str(), dup->second.filename().c_str(), script.filename().c_str());
            continue;
        }
        bool present = !removed.count(link) && (fs::is_symlink(link) || file_exists(link));
        if (present) {
            std::error_code ec;
            if (fs::is_symlink(link, ec)) continue;
            if (is_dir(link) || !st.opt.replace_files) {
                fprintf(stderr, "WARNING   %s exists and is not a symlink; skipping\n", link.c_str());
                continue;
            }
        }
        if (!st.opt.dry_run) {
            std::error_code ec;
            if (present) fs::remove(link, ec);
            fs::create_symlink(script.filename(), link, ec);
            if (ec) { st.error(link, ec.message()); continue; }
        }
        made[link] = script;
        created.push_back(link);
        st.change("csym", st.counts.csym,
                  "linked: " + link.string() + " -> " + script.filename().string());
    }
    return created;
}

// ---------------------------------------------------------------------------
// the single walk
// ---------------------------------------------------------------------------

static void record(const fs::path& path, State& st) {
    auto& v = st.executables[path.filename().string()];
    if (std::find(v.begin(), v.end(), path) == v.end()) v.push_back(path);
}

static bool is_under(const fs::path& p, const fs::path& parent) {
    auto pn = std::mismatch(p.begin(), p.end(), parent.begin(), parent.end());
    return parent.end() == pn.second && p.begin() != pn.second;
}

static std::vector<fs::path> process_directory(const fs::path& directory,
                                               const std::set<fs::path>& on_path,
                                               const fs::path& home,
                                               State& st) {
    std::error_code ec;
    if (!is_dir(directory)) {
        fprintf(stderr, "WARNING   Cannot read %s\n", directory.c_str());
        return {};
    }
    std::vector<fs::path> entries;
    for (const auto& e : fs::directory_iterator(directory, ec)) entries.push_back(e.path());
    if (ec) { fprintf(stderr, "WARNING   Cannot read %s: %s\n", directory.c_str(), ec.message().c_str()); return {}; }
    std::sort(entries.begin(), entries.end(), [](auto& a, auto& b) { return a.filename() < b.filename(); });

    bool in_path = on_path.count(directory) > 0;
    bool in_home = is_under(directory, home) || directory == home;
    std::vector<fs::path> files, subdirs, runnable;
    std::set<fs::path> removed;

    for (const auto& entry : entries) {
        std::error_code lec;
        bool symlink = fs::is_symlink(entry, lec);
        if (symlink) {
            if (in_home && remove_if_broken(entry, st)) { removed.insert(entry); continue; }
        } else if (fs::is_directory(entry, lec)) {
            if (in_home && !st.opt.flat &&
                std::find(SKIP_DIRS.begin(), SKIP_DIRS.end(), entry.filename().string()) == SKIP_DIRS.end())
                subdirs.push_back(entry);
            continue;
        }
        if (!fs::is_regular_file(entry, lec)) continue;
        files.push_back(entry);
        if (in_home && !symlink)
            fix_shebang(entry, st);  // before chmod, so new shebangs count
        if (in_path && make_executable(entry, st))
            runnable.push_back(entry);
    }

    if (in_path && in_home) {
        std::map<std::string, fs::path> by_name;
        for (auto& p : files) by_name[p.filename().string()] = p;
        for (const auto& link : make_links(directory, files, removed, st)) {
            std::string base = link.filename().string();
            for (const auto& ext : LINK_EXTS) {
                auto it = by_name.find(base + ext);
                if (it != by_name.end()) {
                    if (std::find(runnable.begin(), runnable.end(), it->second) != runnable.end())
                        runnable.push_back(link);
                    break;
                }
            }
        }
    }
    for (const auto& p : runnable) record(p, st);
    return subdirs;
}

static void walk(const std::vector<fs::path>& directories, const fs::path& home, State& st) {
    std::set<fs::path> on_path(directories.begin(), directories.end());
    for (const auto& top : directories) {  // PATH order decides which command is ACTIVE
        std::vector<fs::path> stack = {top};
        while (!stack.empty()) {
            fs::path dir = stack.back(); stack.pop_back();
            if (st.visited.count(dir)) continue;
            if (dir != top && on_path.count(dir)) continue;  // nested PATH dir: own turn
            st.visited.insert(dir);
            std::vector<fs::path> subs = process_directory(dir, on_path, home, st);
            for (auto it = subs.rbegin(); it != subs.rend(); ++it) stack.push_back(*it);
        }
    }
}

// ---------------------------------------------------------------------------
// diagnostics
// ---------------------------------------------------------------------------

static bool report(const std::vector<std::string>& entries,
                   const std::vector<fs::path>& directories,
                   State& st, const fs::path& alias_path, const fs::path& func_path) {
    printf("\n--- PATH DIAGNOSTICS ---\n");
    printf("Total PATH entries: %zu\n", entries.size());
    printf("Unique existing directories: %zu\n", directories.size());

    std::map<std::string, int> dup; for (auto& e : entries) dup[e]++;
    for (auto& [e, n] : dup) if (n > 1) printf("  Duplicate entry: %s (x%d)\n", e.c_str(), n);
    {
        std::set<std::string> seen;
        for (auto& e : entries) if (seen.insert(e).second && !is_dir(fs::path(e)))
            printf("  Missing directory: %s\n", e.c_str());
    }

    printf("Unique commands: %zu\n", st.executables.size());
    bool shadowed_any = false;
    std::map<std::string, std::vector<fs::path>> sorted_exec(st.executables.begin(), st.executables.end());
    for (auto& [name, paths] : sorted_exec) {
        if (paths.size() < 2) continue;
        shadowed_any = true;
        printf("  * %s\n", name.c_str());
        std::string active = file_hash(paths[0]);
        printf("      %s (ACTIVE)\n", paths[0].c_str());
        for (size_t i = 1; i < paths.size(); i++) {
            bool same = !active.empty() && file_hash(paths[i]) == active;
            printf("      %s (SHADOWED, %s)\n", paths[i].c_str(), same ? "identical" : "differs");
        }
    }

    // aliases:  ^alias NAME=
    // functions: ^function NAME( or ^NAME()
    std::set<std::string> aliases, functions;
    {
        bool ok; std::string text = read_file(alias_path, &ok);
        std::istringstream ss(text); std::string line;
        while (std::getline(ss, line)) {
            size_t a = line.find_first_not_of(" \t");
            if (a == std::string::npos || line.compare(a, 6, "alias ") != 0) continue;
            size_t n = a + 6, e = n;
            while (e < line.size() && (isalnum((unsigned char)line[e]) || line[e]=='_' || line[e]=='-')) e++;
            if (e > n && e < line.size() && line[e] == '=')
                aliases.insert(line.substr(n, e - n));
        }
    }
    {
        bool ok; std::string text = read_file(func_path, &ok);
        std::istringstream ss(text); std::string line;
        while (std::getline(ss, line)) {
            size_t a = line.find_first_not_of(" \t");
            if (a == std::string::npos) continue;
            std::string t = line.substr(a);
            std::string name;
            if (starts_with(t, "function ")) {
                size_t n = 9, e = n;
                while (e < t.size() && (isalnum((unsigned char)t[e]) || t[e]=='_' || t[e]=='-')) e++;
                name = t.substr(n, e - n);
                if (name.empty() || e >= t.size()) continue;
                size_t p = e; while (p < t.size() && t[p] == ' ') p++;
                if (p >= t.size() || t[p] != '(') name.clear();
            } else {
                size_t e = 0;
                while (e < t.size() && (isalnum((unsigned char)t[e]) || t[e]=='_' || t[e]=='-')) e++;
                if (e + 1 < t.size() && t[e] == '(' && t[e+1] == ')') name = t.substr(0, e);
            }
            if (!name.empty()) functions.insert(name);
        }
    }
    bool conflicts = false;
    for (const char* kind : {"Alias", "Function"}) {
        const std::set<std::string>& names = kind[0] == 'A' ? aliases : functions;
        for (const auto& name : names) {
            auto it = st.executables.find(name);
            if (it == st.executables.end()) continue;
            conflicts = true;
            printf("%s '%s' conflicts with %s\n", kind, name.c_str(), it->second[0].c_str());
        }
    }
    return conflicts || shadowed_any;
}

static std::string escape_shell(const std::string& s) {
    std::string out; out.reserve(s.size());
    for (char c : s) {
        if (c == '\\' || c == '"' || c == '$' || c == '`') out += '\\';
        out += c;
    }
    return out;
}

static void update_rc_file(const fs::path& rc_path, const std::vector<std::string>& entries, State& st) {
    if (!file_exists(rc_path)) { st.error(rc_path, "rc file not found"); return; }
    // unique, order-preserving join
    std::string unique; {
        std::set<std::string> seen;
        for (const auto& e : entries)
            if (seen.insert(e).second) { if (!unique.empty()) unique += ":"; unique += e; }
    }
    std::string block = std::string(RC_BEGIN) + "\nexport PATH=\"" + escape_shell(unique) + "\"\n" + RC_END + "\n";
    try {
        fs::path target = fs::canonical(rc_path);  // keep symlinked rc a symlink
        std::string content = read_file(target);
        // remove previous marked block (no regex: manual scan)
        std::string rest;
        {
            std::istringstream ss(content); std::string line;
            bool in_block = false;
            while (std::getline(ss, line)) {
                std::string t = trim(line);
                if (t == RC_BEGIN) { in_block = true; continue; }
                if (t == RC_END)   { in_block = false; continue; }
                if (!in_block) rest += line + "\n";
            }
            if (content == std::string(RC_BEGIN) + "\n") { /* degenerate */ }
        }
        if (!rest.empty() && rest.back() != '\n') rest += "\n";
        std::string new_content = rest + block;
        if (new_content == content) return;
        if (!st.opt.dry_run) {
            std::error_code ec;
            fs::copy_file(target, target.string() + ".backup", fs::copy_options::overwrite_existing, ec);
            if (ec) st.error(target, ec.message());
            atomic_write(target, new_content, file_mode(target) & 07777);
        }
        st.change("rc", st.counts.rc, "updated PATH block in " + target.string());
    } catch (const std::exception& e) {
        st.error(rc_path, e.what());
    }
}

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------

static void usage() {
    fputs(
        "usage: binkit [-n] [--check] [--flat] [--replace-files] [--assume LANG]\n"
        "              [--validate] [--backup] [--extensions EXT ...] [--exclude GLOB ...]\n"
        "              [--fix-dedup] [--rc-file PATH] [--alias-file PATH] [--func-file PATH]\n",
        stderr);
}

static Options parse_args(int argc, char** argv) {
    Options o;
    fs::path home = getenv("HOME") ? getenv("HOME") : "/data/data/com.termux/files/home";
    o.rc_file = home / ".zshrc";
    o.alias_file = home / ".config/zsh.d/aliases.zsh";
    o.func_file = home / ".config/zsh.d/functions.zsh";
    std::vector<std::string> pos;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto need = [&](const char* what) -> std::string {
            if (i + 1 >= argc) { fprintf(stderr, "missing value for %s\n", what); exit(2); }
            return argv[++i];
        };
        if (a == "-n" || a == "--dry-run") o.dry_run = true;
        else if (a == "--check") o.check = true;
        else if (a == "--flat") o.flat = true;
        else if (a == "--replace-files") o.replace_files = true;
        else if (a == "--backup") o.backup = true;
        else if (a == "--diff") { /* diffs are part of normal verbose output */ }
        else if (a == "--validate") o.validate = true;
        else if (a == "--no-validate") o.validate = false;
        else if (a == "--fix-dedup") o.fix_dedup = true;
        else if (a == "--assume") o.assume = need("--assume");
        else if (a == "--extensions") {
            while (i + 1 < argc && argv[i+1][0] != '-') o.extensions.push_back(argv[++i]);
        }
        else if (a == "--exclude") {
            while (i + 1 < argc && argv[i+1][0] != '-') o.exclude.push_back(argv[++i]);
        }
        else if (a == "--rc-file") o.rc_file = need("--rc-file");
        else if (a == "--alias-file") o.alias_file = need("--alias-file");
        else if (a == "--func-file") o.func_file = need("--func-file");
        else if (a == "--log-level") o.log_level = need("--log-level");
        else if (a == "-h" || a == "--help") { usage(); exit(0); }
        else { fprintf(stderr, "unknown arg: %s\n", a.c_str()); usage(); exit(2); }
    }
    if (ASSUME_TO_SUFFIX.find(o.assume) == ASSUME_TO_SUFFIX.end() && !o.assume.empty()) {
        fprintf(stderr, "invalid --assume '%s'\n", o.assume.c_str()); exit(2);
    }
    for (auto& e : o.extensions) {
        std::string s = e; std::transform(s.begin(), s.end(), s.begin(), ::tolower);
        if (!s.empty() && s[0] != '.') s = "." + s;
        e = s;
    }
    if (o.check) o.dry_run = true;
    return o;
}

int main(int argc, char** argv) {
    Options opt = parse_args(argc, argv);
    State st(opt);

    // PATH entries (existing dirs, deduplicated by real location)
    std::vector<std::string> entries;
    {
        const char* pe = getenv("PATH");
        std::istringstream ss(pe ? pe : "");
        std::string tok;
        while (std::getline(ss, tok, ':'))
            if (!tok.empty()) entries.push_back(tok);
    }
    std::vector<fs::path> directories;
    {
        std::set<std::string> resolved;
        for (const auto& e : entries) {
            fs::path d(e);
            std::error_code ec;
            if (!fs::is_directory(d, ec)) continue;
            fs::path real = fs::weakly_canonical(d, ec);
            if (ec) real = d;
            if (resolved.insert(real.string()).second) directories.push_back(d);
        }
    }

    fs::path home = getenv("HOME") ? getenv("HOME") : "/data/data/com.termux/files/home";
    std::error_code ec;
    home = fs::canonical(home, ec); if (ec) home = getenv("HOME");

    walk(directories, home, st);
    bool conflicts = report(entries, directories, st, opt.alias_file, opt.func_file);
    if (opt.fix_dedup) update_rc_file(opt.rc_file, entries, st);

    Counts& c = st.counts;
    printf("\nSummary%s: dirs=%zu blink=%ld csym=%ld shebang=%ld chmod=%ld rc=%ld errors=%ld\n",
           st.opt.dry_run ? " (dry run)" : "", st.visited.size(),
           c.blink, c.csym, c.shebang, c.chmod, c.rc, c.errors);

    if (opt.check) {
        long changes = c.blink + c.csym + c.shebang + c.chmod + c.rc;
        return (changes || c.errors) ? 1 : 0;
    }
    return (c.errors || conflicts) ? 1 : 0;
}
