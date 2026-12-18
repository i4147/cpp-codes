// merger.cpp — C++ port of the Python merger, optimized for Termux
// Build: g++ -std=c++17 -O2 -o merger merger.cpp
// (Termux: pkg install clang  or  pkg install g++ ; and pkg install termux-api)

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fnmatch.h>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static constexpr size_t MAX_CLIPBOARD_BYTES = 1024u * 512u;
static constexpr const char *FILE_MARKER = "# File: ";

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------

static std::string expanduser(std::string s) {
    if (!s.empty() && s[0] == '~') {
        const char *home = std::getenv("HOME");
        if (home) return std::string(home) + s.substr(1);
    }
    return s;
}

static std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    return s;
}

static std::string format_number(size_t n) {
    std::string s = std::to_string(n), out;
    int count = 0;
    for (int i = (int)s.size() - 1; i >= 0; --i) {
        if (count > 0 && count % 3 == 0) out += ',';
        out += s[i];
        ++count;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

// Path.relative_to(cwd) → relative string, else absolute
static std::string display_path(const fs::path &p, const fs::path &cwd) {
    std::error_code ec;
    fs::path rel = fs::relative(p, cwd, ec);
    if (ec) return p.generic_string();
    auto it = rel.begin();
    if (it != rel.end() && it->string() == "..") return p.generic_string();
    return rel.generic_string();
}

// Path.suffix.lstrip('.').lower() with Python's hidden-file rule:
// ".bashrc" → "" ; "foo.tar.gz" → "gz"
static std::string get_extension(const fs::path &p) {
    std::string name = p.filename().string();
    if (!name.empty() && name[0] == '.' && name.find('.', 1) == std::string::npos)
        return "";
    std::string ext = p.extension().string();
    if (!ext.empty() && ext[0] == '.') ext = ext.substr(1);
    return lower(ext);
}

static bool read_file(const fs::path &p, std::string &out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    if (!f.good() && !f.eof()) return false;
    out = ss.str();
    return true;
}

static bool is_binary(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return true;
    char buf[8192];
    f.read(buf, sizeof(buf));
    std::streamsize n = f.gcount();
    for (std::streamsize i = 0; i < n; ++i)
        if (buf[i] == '\0') return true;
    return false;
}

static bool atomic_write(const fs::path &p, const std::string &content) {
    fs::path tmp = p; tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(content.data(), (std::streamsize)content.size());
        if (!f) { f.close(); fs::remove(tmp); return false; }
    }
    std::error_code ec;
    fs::rename(tmp, p, ec);
    if (ec) { fs::remove(tmp, ec); return false; }
    return true;
}

static std::string random_filename() {
    static std::mt19937_64 rng(std::random_device{}());
    static const char *hex = "0123456789abcdef";
    std::string s;
    s.reserve(12);
    for (int i = 0; i < 12; ++i) s += hex[rng() % 16];
    return s;
}

// ---------------------------------------------------------------------------
// exclude logic
// ---------------------------------------------------------------------------

struct ExcludeRules {
    std::vector<std::string> patterns;   // globs like "*.min.js", "node_modules"
    std::vector<std::string> path_frags; // plain substrings like "src/generated"

    bool empty() const { return patterns.empty() && path_frags.empty(); }
};

static ExcludeRules g_exclude;

// Does any glob in `patterns` match `name`? Uses fnmatch with FNM_PATHNAME
// so "*" does NOT cross a '/'.
static bool glob_match(const std::string &name, const std::string &pattern) {
    return ::fnmatch(pattern.c_str(), name.c_str(), FNM_PATHNAME) == 0;
}

// Normalize a path-fragment: unify separators, trim leading/trailing '/'.
static std::string normalize_frag(std::string f) {
    std::replace(f.begin(), f.end(), '\\', '/');
    while (!f.empty() && f.front() == '/') f.erase(f.begin());
    while (!f.empty() && f.back()  == '/') f.pop_back();
    return f;
}

// Return true if `p` (a file or directory) should be excluded, given `cwd`
// so relative paths can be matched against path fragments.
static bool matches_exclude(const fs::path &p, const fs::path &cwd) {
    if (g_exclude.empty()) return false;

    const std::string fname = p.filename().string();

    // 1) filename globs: "*.lock", "README*", "generated"
    for (const auto &pat : g_exclude.patterns)
        if (glob_match(fname, pat)) return true;

    // 2) plain path fragments against the relative path
    if (!g_exclude.path_frags.empty()) {
        std::string rel = display_path(p, cwd); // e.g. "src/generated/foo.cpp"
        std::replace(rel.begin(), rel.end(), '\\', '/');
        for (const auto &raw : g_exclude.path_frags) {
            std::string f = normalize_frag(raw);
            if (f.empty()) continue;
            if (rel == f) return true;
            // leading match: "src/generated" matches "src/generated/foo.cpp"
            if (rel.size() > f.size() && rel.compare(0, f.size(), f) == 0 &&
                rel[f.size()] == '/') return true;
            // middle match: ".../src/generated/..."
            std::string needle = "/" + f + "/";
            if (rel.find(needle) != std::string::npos) return true;
            // trailing match: ".../src/generated"
            std::string suffix = "/" + f;
            if (rel.size() >= suffix.size() &&
                rel.compare(rel.size() - suffix.size(), suffix.size(), suffix) == 0)
                return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// skip logic
// ---------------------------------------------------------------------------

static bool should_skip(const fs::path &p, const fs::path &cwd) {
    if (matches_exclude(p, cwd)) return true;

    std::string name = p.filename().string();
    if (name.size() > 1 && name[0] == '.') return true;

    static const std::set<std::string> skip_dirs = {
        ".git", ".hg", ".svn", "node_modules", "__pycache__",
        "venv", ".venv", "env", ".env", "dist", "build",
        ".idea", ".vscode", ".mypy_cache", ".pytest_cache",
        "merged",
    };
    std::error_code ec;
    if (fs::is_directory(p, ec) && skip_dirs.count(name)) return true;

    static const std::set<std::string> skip_ext = {
        "pyc","pyo","so","o","a","dll","dylib","lib",
        "zip","tar","gz","bz2","xz","7z","rar","tgz",
        "png","jpg","jpeg","gif","bmp","ico","webp","tiff",
        "mp3","mp4","wav","avi","mkv","flac","ogg","webm","m4a",
        "pdf","doc","docx","xls","xlsx","ppt","pptx",
        "exe","bin","class","jar","war","wasm",
        "ttf","otf","woff","woff2","eot",
        "db","sqlite","sqlite3",
        "lock",
    };
    std::string ext = get_extension(p);
    if (!ext.empty() && skip_ext.count(ext)) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Python comment / docstring stripper
// ---------------------------------------------------------------------------
// Behaviour notes vs. the libcst version:
//   * all `#` comments are removed
//   * lines that become whitespace-only because they were comment-only are
//     dropped entirely
//   * string literals that sit alone on their logical line at bracket depth 0
//     are removed (this covers module / function / class docstrings and the
//     occasional bare-string "dead code" line; it does NOT insert `pass`
//     when the body would become empty — for a *merge* file this is fine,
//     and it's strictly safer than trying to guess at indentation edges).
// ---------------------------------------------------------------------------

struct PyTok {
    enum Kind { Str, Comment, Newline, Whitespace, Other } kind;
    std::string text;
};

static bool is_py_prefix(const std::string &ident) {
    static const std::set<std::string> s = {"r","b","u","f","rb","br","fr","rf"};
    return s.count(lower(ident)) > 0;
}

// Parse a Python string literal starting at `pos` (possibly with a prefix).
// Returns {token_text, end_pos}. If there is no string at `pos`, end_pos == pos.
static std::pair<std::string, size_t> parse_py_string(const std::string &src, size_t pos) {
    size_t i = pos, n = src.size();
    // optional prefix
    while (i < n && (std::isalnum((unsigned char)src[i]) || src[i] == '_')) ++i;
    if (i >= n || (src[i] != '\'' && src[i] != '"')) return {src.substr(pos, i - pos), pos};

    char q = src[i++];
    std::string tok = src.substr(pos, i - pos);

    if (i < n && src[i] == q) {
        tok += q; ++i;
        if (i < n && src[i] == q) {
            tok += q; ++i;
            std::string close(3, q);
            size_t j = src.find(close, i);
            if (j == std::string::npos) { tok += src.substr(i); i = n; }
            else { tok += src.substr(i, j - i + 3); i = j + 3; }
            return {tok, i};
        }
        return {tok, i};
    }
    while (i < n) {
        char c = src[i];
        if (c == '\\' && i + 1 < n) { tok += c; tok += src[i + 1]; i += 2; continue; }
        tok += c; ++i;
        if (c == q || c == '\n') break;
    }
    return {tok, i};
}

static std::vector<PyTok> tokenize_python(const std::string &src) {
    std::vector<PyTok> out;
    size_t i = 0, n = src.size();
    while (i < n) {
        char c = src[i];

        if (c == '#') {
            size_t j = src.find('\n', i);
            if (j == std::string::npos) j = n;
            out.push_back({PyTok::Comment, src.substr(i, j - i)});
            i = j;
            continue;
        }
        if (c == '\n') { out.push_back({PyTok::Newline, "\n"}); ++i; continue; }
        if (c == ' ' || c == '\t' || c == '\r') {
            size_t j = i;
            while (j < n && (src[j] == ' ' || src[j] == '\t' || src[j] == '\r')) ++j;
            out.push_back({PyTok::Whitespace, src.substr(i, j - i)});
            i = j;
            continue;
        }
        if (c == '\'' || c == '"') {
            auto [tok, end] = parse_py_string(src, i);
            out.push_back({PyTok::Str, std::move(tok)});
            i = end;
            continue;
        }
        if (std::isalpha((unsigned char)c) || c == '_') {
            size_t j = i;
            while (j < n && (std::isalnum((unsigned char)src[j]) || src[j] == '_')) ++j;
            std::string ident = src.substr(i, j - i);
            if (j < n && (src[j] == '\'' || src[j] == '"') && is_py_prefix(ident)) {
                auto [tok, end] = parse_py_string(src, i);
                out.push_back({PyTok::Str, std::move(tok)});
                i = end;
            } else {
                out.push_back({PyTok::Other, std::move(ident)});
                i = j;
            }
            continue;
        }
        out.push_back({PyTok::Other, std::string(1, c)});
        ++i;
    }
    return out;
}

static std::string strip_python(const std::string &src) {
    auto toks = tokenize_python(src);

    // Compute bracket depth *before* each token (so an opening bracket's
    // following tokens see the incremented depth).
    std::vector<int> depth(toks.size(), 0);
    int d = 0;
    for (size_t i = 0; i < toks.size(); ++i) {
        depth[i] = d;
        if (toks[i].kind == PyTok::Other && toks[i].text.size() == 1) {
            char c = toks[i].text[0];
            if (c == '(' || c == '[' || c == '{') ++d;
            else if (c == ')' || c == ']' || c == '}') d = std::max(0, d - 1);
        }
    }

    // Split into "logical lines" terminated by Newline tokens.
    std::vector<std::vector<size_t>> lines;  // indices into toks
    std::vector<size_t> current;
    for (size_t i = 0; i < toks.size(); ++i) {
        if (toks[i].kind == PyTok::Newline) {
            current.push_back(i);
            lines.push_back(std::move(current));
            current.clear();
        } else {
            current.push_back(i);
        }
    }
    if (!current.empty()) lines.push_back(std::move(current));

    std::string out;
    for (auto &idx : lines) {
        // strip comments
        bool had_comment = false;
        std::vector<size_t> kept;
        for (size_t i : idx) {
            if (toks[i].kind == PyTok::Comment) { had_comment = true; continue; }
            kept.push_back(i);
        }

        bool only_ws_nl = true;
        for (size_t i : kept)
            if (toks[i].kind != PyTok::Whitespace && toks[i].kind != PyTok::Newline) {
                only_ws_nl = false; break;
            }
        if (only_ws_nl && had_comment) continue;  // comment-only line

        // Standalone-string docstring?
        std::vector<size_t> meaningful;
        for (size_t i : kept)
            if (toks[i].kind != PyTok::Whitespace && toks[i].kind != PyTok::Newline)
                meaningful.push_back(i);
        if (meaningful.size() == 1 && toks[meaningful[0]].kind == PyTok::Str &&
            depth[meaningful[0]] == 0)
            continue;  // drop docstring line

        for (size_t i : kept) out += toks[i].text;
    }
    return out;
}

// ---------------------------------------------------------------------------
// merge machinery
// ---------------------------------------------------------------------------

struct FileContent { fs::path path; std::string content; };

static std::string build_merged_content(const std::vector<FileContent> &files,
                                        const fs::path &cwd) {
    std::string out;
    for (auto &fc : files) {
        out += FILE_MARKER;
        out += display_path(fc.path, cwd);
        out += '\n';
        out += fc.content;
        if (fc.content.empty() || fc.content.back() != '\n') out += '\n';
    }
    return out;
}

static size_t merged_content_byte_size(const std::vector<FileContent> &files,
                                       const fs::path &cwd) {
    size_t total = 0;
    for (auto &fc : files) {
        total += std::strlen(FILE_MARKER) + display_path(fc.path, cwd).size() + 1;
        total += fc.content.size();
        if (fc.content.empty() || fc.content.back() != '\n') total += 1;
    }
    return total;
}

static bool copy_to_clipboard(const std::string &content) {
    if (content.empty()) return true;
    size_t size = content.size();
    if (size > MAX_CLIPBOARD_BYTES) {
        std::cout << "ℹ️  Merged content is " << format_number(size)
                  << " bytes (> 1 MB), skipping clipboard.\n";
        return true;
    }
    // The whole point of piping: avoid E2BIG from passing content via argv.
    FILE *pipe = popen("termux-clipboard-set", "w");
    if (!pipe) {
        std::cerr << "❌ Could not launch termux-clipboard-set "
                     "(is termux-api installed?)\n";
        return false;
    }
    size_t written = std::fwrite(content.data(), 1, content.size(), pipe);
    int rc = pclose(pipe);
    if (written != content.size() || rc != 0) {
        std::cerr << "❌ Failed to copy to clipboard (exit code " << rc << ")\n";
        return false;
    }
    std::cout << "✅ merged content copied to clipboard.\n";
    return true;
}

static void write_merged_file(const fs::path &output_file,
                              const std::vector<FileContent> &files,
                              const fs::path &cwd) {
    std::ofstream out(output_file, std::ios::binary);
    if (!out) {
        std::cerr << "❌ Error writing output file " << output_file << "\n";
        return;
    }
    size_t total = 0;
    int count = 0;
    for (auto &fc : files) {
        std::string header = std::string(FILE_MARKER) + display_path(fc.path, cwd) + "\n";
        out << header << fc.content;
        bool need_nl = fc.content.empty() || fc.content.back() != '\n';
        if (need_nl) out << '\n';
        total += header.size() + fc.content.size() + (need_nl ? 1 : 0);
        ++count;
    }
    out.close();
    if (!out) {
        std::cerr << "❌ Error writing output file " << output_file << "\n";
        std::error_code ec; fs::remove(output_file, ec);
        return;
    }
    std::cout << "✅ Merged " << count << " files (" << format_number(total)
              << " bytes) into: " << output_file.string() << "\n";
}

static void collect_in_dir(const fs::path &dir, const fs::path &cwd,
                           std::vector<fs::path> &out) {
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec) return;
    for (auto &entry : it) {
        const fs::path &p = entry.path();
        if (should_skip(p, cwd)) continue;
        std::error_code ec2;
        if (entry.is_directory(ec2)) {
            collect_in_dir(p, cwd, out);
        } else if (entry.is_regular_file(ec2)) {
            if (!is_binary(p)) out.push_back(p);
        }
    }
}

static std::vector<fs::path> collect_files(const std::vector<std::string> &inputs,
                                           const fs::path &cwd) {
    std::vector<fs::path> result;
    if (inputs.empty()) {
        collect_in_dir(cwd, cwd, result);
        std::sort(result.begin(), result.end());
        return result;
    }
    std::set<fs::path> seen;
    for (auto &in : inputs) {
        fs::path item = fs::absolute(fs::path(expanduser(in)));
        std::error_code ec;
        if (fs::is_directory(item, ec)) {
            collect_in_dir(item, cwd, result);
        } else if (fs::is_regular_file(item, ec)) {
            if (!should_skip(item, cwd)) seen.insert(item);
        } else {
            std::cerr << "❌ Input not found: " << in << "\n";
        }
    }
    for (auto &p : result) if (!should_skip(p, cwd)) seen.insert(p);
    result.assign(seen.begin(), seen.end());
    std::sort(result.begin(), result.end());
    return result;
}

static std::vector<fs::path> merge_files_by_type(
    std::vector<fs::path> files, const fs::path &cwd,
    const std::vector<std::string> &ext_filter, bool group_by_ext, bool write,
    const fs::path *output_dir)
{
    if (!ext_filter.empty()) {
        std::set<std::string> allowed;
        for (auto &e : ext_filter) {
            std::string s = lower(e);
            if (!s.empty() && s[0] == '.') s = s.substr(1);
            allowed.insert(s);
        }
        std::vector<fs::path> kept;
        for (auto &p : files) if (allowed.count(get_extension(p))) kept.push_back(p);
        files.swap(kept);
    }

    std::vector<FileContent> valid;
    for (auto &p : files) {
        if (should_skip(p, cwd)) continue;
        std::string content;
        if (!read_file(p, content)) continue;
        if (get_extension(p) == "py") content = strip_python(content);
        bool non_ws = false;
        for (char c : content) if (!std::isspace((unsigned char)c)) { non_ws = true; break; }
        if (non_ws) valid.push_back({p, std::move(content)});
    }

    if (valid.empty()) {
        std::cout << "ℹ️  No files to merge.\n";
        return {};
    }

    std::vector<fs::path> output_files;

    if (!group_by_ext) {
        size_t total_size = merged_content_byte_size(valid, cwd);
        if (write) {
            fs::path base_dir = output_dir ? *output_dir : cwd;
            std::error_code ec; fs::create_directories(base_dir, ec);
            fs::path out_file = base_dir / (random_filename() + ".txt");
            std::set<std::string> exts;
            for (auto &fc : valid) exts.insert(get_extension(fc.path));
            if (exts.size() == 1 && ext_filter.empty()) {
                std::string e = *exts.begin();
                if (!e.empty())
                    out_file = base_dir / (random_filename() + "." + e);
            }
            write_merged_file(out_file, valid, cwd);
            output_files.push_back(out_file);
        }
        if (total_size <= MAX_CLIPBOARD_BYTES)
            copy_to_clipboard(build_merged_content(valid, cwd));
        else
            std::cout << "ℹ️  Merged content is " << format_number(total_size)
                      << " bytes (> 1 MB), skipping clipboard.\n";
        return output_files;
    }

    std::map<std::string, std::vector<FileContent>> groups;
    for (auto &fc : valid) groups[get_extension(fc.path)].push_back(fc);

    fs::path base_out = output_dir ? *output_dir : cwd / "merged";
    if (write) { std::error_code ec; fs::create_directories(base_out, ec); }

    std::string combined;
    size_t combined_size = 0;
    bool clipboard_skipped = false;

    for (auto &[ext, group_files] : groups) {
        std::string group_content = build_merged_content(group_files, cwd);
        if (!clipboard_skipped) {
            size_t gb = group_content.size();
            if (combined_size + gb <= MAX_CLIPBOARD_BYTES) {
                combined += group_content;
                combined_size += gb;
            } else {
                clipboard_skipped = true;
                std::cout << "ℹ️  Combined merged content exceeds 1 MB, skipping clipboard.\n";
            }
        }
        if (write) {
            fs::path out_file = base_out /
                (random_filename() + (ext.empty() ? ".txt" : "." + ext));
            write_merged_file(out_file, group_files, cwd);
            output_files.push_back(out_file);
        }
    }
    if (!clipboard_skipped && !combined.empty()) copy_to_clipboard(combined);
    return output_files;
}

// ---------------------------------------------------------------------------
// unmerge
// ---------------------------------------------------------------------------

static std::vector<fs::path> unmerge_file(const fs::path &merged_file,
                                          const fs::path &output_dir) {
    std::error_code ec;
    if (!fs::is_regular_file(merged_file, ec)) {
        std::cerr << "❌ File not found: " << merged_file << "\n";
        return {};
    }
    std::string content;
    if (!read_file(merged_file, content)) {
        std::cerr << "❌ Cannot read " << merged_file << "\n";
        return {};
    }

    // Python's split("\n") semantics, so the trailing-blank-line behaviour matches.
    std::vector<std::string> lines;
    {
        size_t start = 0;
        for (size_t i = 0; i < content.size(); ++i) {
            if (content[i] == '\n') {
                lines.push_back(content.substr(start, i - start));
                start = i + 1;
            }
        }
        lines.push_back(content.substr(start));
    }

    std::vector<fs::path> written;
    fs::path current_path;
    std::vector<std::string> buffer;

    auto flush = [&]() {
        if (current_path.empty()) return;
        fs::path target = output_dir / current_path;

        // Honour -x on unmerge too: skip files whose relative path matches.
        if (matches_exclude(target, output_dir)) {
            buffer.clear();
            current_path.clear();
            return;
        }

        try {
            std::error_code ec2;
            fs::create_directories(target.parent_path(), ec2);
            if (!buffer.empty() && buffer.back().empty()) buffer.pop_back();
            std::string joined;
            for (size_t i = 0; i < buffer.size(); ++i) {
                if (i) joined += '\n';
                joined += buffer[i];
            }
            if (!atomic_write(target, joined))
                std::cerr << "❌ Error writing " << target << "\n";
            else
                written.push_back(target);
        } catch (const std::exception &e) {
            std::cerr << "❌ Error writing " << target << ": " << e.what() << "\n";
        }
        buffer.clear();
    };

    for (auto &line : lines) {
        if (line.rfind(FILE_MARKER, 0) == 0) {
            flush();
            std::string rel = line.substr(std::strlen(FILE_MARKER));
            while (!rel.empty() && std::isspace((unsigned char)rel.back())) rel.pop_back();
            while (!rel.empty() && std::isspace((unsigned char)rel.front())) rel.erase(0, 1);
            current_path = rel.empty() ? fs::path() : fs::path(rel);
        } else if (!current_path.empty()) {
            buffer.push_back(line);
        }
    }
    flush();

    if (written.empty())
        std::cout << "ℹ️  No files extracted (missing '" << FILE_MARKER << "' markers).\n";
    else
        std::cout << "✅ Extracted " << written.size()
                  << " files into: " << output_dir.string() << "\n";
    return written;
}

// ---------------------------------------------------------------------------
// args + driver
// ---------------------------------------------------------------------------

struct Args {
    std::vector<std::string> inputs;
    std::vector<std::string> extensions;
    std::vector<std::string> excludes;
    bool group = false;
    bool write = false;
    std::string output;
    bool unmerge = false;
    std::string file;
};

static void print_help() {
    std::cout <<
        "usage: merger [-h] [-e EXT [EXT ...]] [-x PAT [PAT ...]] [-c] [-w] [-o OUTPUT] [-u] [inputs ...] [file]\n\n"
        "Merge one or more text files or directories. With no input, recursively\n"
        "merge text files in the current directory.\n\n"
        "positional arguments:\n"
        "  inputs                One or more text files or directories to merge\n"
        "  file                  Path to the merged file to split (used with -u)\n\n"
        "options:\n"
        "  -h, --help            show this help message and exit\n"
        "  -e, --extensions E [E ...]\n"
        "                        File extensions to merge (e.g., py cpp js)\n"
        "  -x, --exclude PAT [PAT ...]\n"
        "                        Exclude files/dirs matching any pattern\n"
        "                        (name globs, bare extensions, or path fragments)\n"
        "  -c, --group           Group files by extension and output multiple files in \"merged\"\n"
        "  -w, --write           Write merged output to file(s) (default: only copy to clipboard)\n"
        "  -o, --output OUTPUT   Directory in which merged output file(s) are written\n"
        "  -u, --unmerge         Split a previously merged file (path given as positional)\n\n"
        "Examples:\n"
        "  merger                          # Merge text files recursively in .\n"
        "  merger file1.txt src/           # Merge a file and a directory\n"
        "  merger -w                       # Merge and write output to file(s)\n"
        "  merger -e py cpp                # Merge only .py and .cpp files\n"
        "  merger -w -c                    # Group by extension and write\n"
        "  merger -c -e py cpp             # Group .py and .cpp files by extension\n"
        "  merger -x '*.min.js' node_modules  # Skip minified + deps\n"
        "  merger -w -x src/generated tests   # Skip two trees\n"
        "  merger -e py -x venv .venv         # Only .py, no virtualenvs\n"
        "  merger -u merged.txt            # Split a previously merged file\n";
}

static Args parse_args(int argc, char **argv) {
    Args args;
    std::vector<std::string> positionals;
    int i = 1;
    while (i < argc) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") { print_help(); std::exit(0); }
        else if (a == "-e" || a == "--extensions") {
            ++i;
            while (i < argc && (argv[i][0] != '-' || argv[i][1] == '\0')) {
                args.extensions.push_back(argv[i]);
                ++i;
            }
            continue;
        }
        else if (a == "-x" || a == "--exclude") {
            ++i;
            size_t before = args.excludes.size();
            while (i < argc && (argv[i][0] != '-' || argv[i][1] == '\0')) {
                args.excludes.push_back(argv[i]);
                ++i;
            }
            if (args.excludes.size() == before) {
                std::cerr << "❌ -x requires at least one pattern\n";
                std::exit(1);
            }
            continue;
        }
        else if (a == "-c" || a == "--group") args.group = true;
        else if (a == "-w" || a == "--write") args.write = true;
        else if (a == "-o" || a == "--output") {
            ++i;
            if (i >= argc) { std::cerr << "❌ -o requires an argument\n"; std::exit(1); }
            args.output = argv[i];
        }
        else if (a == "-u" || a == "--unmerge") args.unmerge = true;
        else if (a == "--") {
            ++i;
            while (i < argc) positionals.push_back(argv[i++]);
            break;
        }
        else if (a.size() > 1 && a[0] == '-') {
            std::cerr << "❌ Unknown option: " << a << "\n";
            std::exit(1);
        }
        else positionals.push_back(a);
        ++i;
    }
    args.inputs = positionals;
    if (args.unmerge && !positionals.empty()) args.file = positionals.back();
    return args;
}

static void build_exclude_rules(const std::vector<std::string> &excludes) {
    g_exclude = ExcludeRules{};
    for (const auto &pat : excludes) {
        if (pat.find('/') != std::string::npos) {
            // Path fragment (e.g. "src/generated")
            g_exclude.path_frags.push_back(pat);
        } else {
            bool has_glob = pat.find_first_of("*?[") != std::string::npos;
            bool has_dot  = pat.find('.') != std::string::npos;
            if (!has_glob && !has_dot && pat.size() <= 8) {
                // Bare token: treat as extension OR bare name
                g_exclude.patterns.push_back("*." + pat);
                g_exclude.patterns.push_back(pat);
            } else {
                g_exclude.patterns.push_back(pat);
            }
        }
    }
}

static void merge_files(const Args &args) {
    fs::path cwd = fs::current_path();
    build_exclude_rules(args.excludes);

    auto files = collect_files(args.inputs, cwd);
    if (files.empty()) {
        std::cout << "ℹ️  No input files found.\n";
        return;
    }
    if (!args.extensions.empty()) {
        std::cout << "🔍 Filtering for extensions: ";
        for (size_t i = 0; i < args.extensions.size(); ++i) {
            if (i) std::cout << ", ";
            std::cout << args.extensions[i];
        }
        std::cout << "\n";
    }
    if (!args.excludes.empty()) {
        std::cout << "🚫 Excluding: ";
        for (size_t i = 0; i < args.excludes.size(); ++i) {
            if (i) std::cout << ", ";
            std::cout << args.excludes[i];
        }
        std::cout << "\n";
    }
    fs::path output_dir;
    bool has_output = false;
    if (!args.output.empty()) {
        output_dir = fs::absolute(fs::path(expanduser(args.output)));
        std::error_code ec;
        fs::create_directories(output_dir, ec);
        if (ec) {
            std::cerr << "❌ Cannot create output directory " << output_dir
                      << ": " << ec.message() << "\n";
            return;
        }
        has_output = true;
    }
    auto outputs = merge_files_by_type(
        std::move(files), cwd, args.extensions, args.group, args.write,
        has_output ? &output_dir : nullptr);
    if (args.group && !outputs.empty()) {
        fs::path eff = has_output ? output_dir : cwd / "merged";
        std::cout << "📁 All merged files saved in: " << eff.string() << "\n";
    }
}

int main(int argc, char **argv) {
    Args args = parse_args(argc, argv);
    build_exclude_rules(args.excludes);

    if (args.unmerge) {
        std::string target = !args.file.empty() ? args.file
                          : (args.inputs.empty() ? "" : args.inputs[0]);
        if (target.empty()) {
            std::cerr << "❌ Please provide the merged file path: merger -u <file>\n";
            return 1;
        }
        fs::path merged_path = fs::absolute(fs::path(expanduser(target)));
        fs::path output_dir = merged_path.parent_path() /
                              (merged_path.stem().string() + "_unmerged");
        unmerge_file(merged_path, output_dir);
        return 0;
    }

    merge_files(args);
    return 0;
}