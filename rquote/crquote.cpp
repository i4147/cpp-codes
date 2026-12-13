// quote.cpp — port of the Python quote-of-the-moment script
// Compile on Termux:  clang++ -O2 -std=c++20 -o quote quote.cpp
// Usage: ./quote [path/to/quotes.json]

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <sys/ioctl.h>
#include <unistd.h>

namespace {

using RGB3    = std::array<uint8_t, 3>;
using Palette = std::array<RGB3, 5>;

// ---------------------------------------------------------------------------
// Fixed palettes (copied verbatim from the Python dh module)
// ---------------------------------------------------------------------------
const std::vector<Palette> FIXED_PALETTES = {
    {{ {0x2E,0x7B,0xEA},{0x6C,0x5B,0xD8},{0xB6,0x6D,0xB9},{0xE8,0x8A,0xA6},{0xFF,0xB6,0xC1} }},
    {{ {0x33,0xE0,0xA1},{0x19,0xB6,0xD8},{0x2A,0xD5,0x6C},{0x15,0x90,0xD3},{0x0D,0x75,0xB4} }},
    {{ {0x00,0xFF,0xCC},{0x00,0xDD,0xFF},{0x66,0x99,0xFF},{0xAA,0x77,0xFF},{0xFF,0x66,0xDD} }},
    {{ {0x3A,0x0C,0xF0},{0x66,0x1B,0xF6},{0x98,0x2D,0xFF},{0xF2,0x36,0xA3},{0xFF,0x73,0x3F} }},
    {{ {0x07,0x1A,0x40},{0x2E,0x7B,0xEA},{0x7C,0x4D,0xFF},{0xFF,0x6B,0x6B},{0xFF,0xF1,0xD6} }},
    {{ {0x12,0xB8,0xFF},{0x2E,0x7B,0xEA},{0x6C,0x5B,0xD8},{0xC2,0x4B,0xC3},{0xFF,0x88,0xA8} }},
};

std::mt19937_64& rng() {
    static std::mt19937_64 g{std::random_device{}()};
    return g;
}
inline double rnd01() {
    return std::uniform_real_distribution<double>(0.0, 1.0)(rng());
}

// ---------------------------------------------------------------------------
// HSV / RGB helpers
// ---------------------------------------------------------------------------
void hsv_to_rgb(double h, double s, double v, uint8_t& R, uint8_t& G, uint8_t& B) {
    double c  = v * s;
    double hp = h * 6.0;
    double x  = c * (1.0 - std::fabs(std::fmod(hp, 2.0) - 1.0));
    double r = 0, g = 0, b = 0;
    int i = static_cast<int>(hp);
    switch (i) {
        case 0: r=c; g=x; break;
        case 1: r=x; g=c; break;
        case 2: g=c; b=x; break;
        case 3: g=x; b=c; break;
        case 4: r=x; b=c; break;
        default: r=c; b=x; break;
    }
    double m = v - c;
    R = static_cast<uint8_t>(std::lround((r + m) * 255.0));
    G = static_cast<uint8_t>(std::lround((g + m) * 255.0));
    B = static_cast<uint8_t>(std::lround((b + m) * 255.0));
}

void rgb_to_hsv(uint8_t R, uint8_t G, uint8_t B, double& h, double& s, double& v) {
    double r = R / 255.0, g = G / 255.0, b = B / 255.0;
    double mx = std::max({r, g, b});
    double mn = std::min({r, g, b});
    double d  = mx - mn;
    v = mx;
    s = (mx == 0.0) ? 0.0 : d / mx;
    if (d == 0.0) { h = 0.0; return; }
    if (mx == r)      h = std::fmod((g - b) / d, 6.0);
    else if (mx == g) h = (b - r) / d + 2.0;
    else              h = (r - g) / d + 4.0;
    h /= 6.0;
    if (h < 0) h += 1.0;
}

Palette generate_random_palette() {
    const int N = 5;
    double base_h = rnd01();
    double spacing = 1.0 / N;
    double sat_center = 0.72 + (rnd01() - 0.5) * 0.2;
    double val_center = 0.78 + (rnd01() - 0.5) * 0.2;
    Palette p;
    for (int i = 0; i < N; ++i) {
        double jitter = (rnd01() - 0.5) * (spacing * 0.6);
        double h = std::fmod(base_h + i * spacing + jitter, 1.0);
        if (h < 0) h += 1.0;
        double s = std::clamp(sat_center + (rnd01() - 0.5) * 0.18, 0.35, 1.0);
        double v = std::clamp(val_center + (rnd01() - 0.5) * 0.18, 0.35, 1.0);
        hsv_to_rgb(h, s, v, p[i][0], p[i][1], p[i][2]);
    }
    if (rnd01() < 0.25) {
        double dv = (rnd01() - 0.5) * 0.18;
        for (int i = 0; i < N; ++i) {
            double h, s, v;
            rgb_to_hsv(p[i][0], p[i][1], p[i][2], h, s, v);
            v = std::clamp(v + dv, 0.2, 1.0);
            hsv_to_rgb(h, s, v, p[i][0], p[i][1], p[i][2]);
        }
    }
    return p;
}

Palette get_palette() {
    Palette p{};
    bool have = false;
    if (const char* env = std::getenv("PALETTE_NUM")) {
        try {
            int idx = std::stoi(env);
            if (idx >= 0 && idx < static_cast<int>(FIXED_PALETTES.size())) {
                p = FIXED_PALETTES[idx];
                have = true;
            }
        } catch (...) {}
    }
    if (!have) p = generate_random_palette();
    std::shuffle(p.begin(), p.end(), rng());
    return p;
}

RGB3 blend(RGB3 c1, RGB3 c2, double t) {
    t = std::pow(t, 1.47);
    t = 0.82 * t + 0.08 * std::sin(3.2 * t);
    auto lerp = [](double a, double b, double tt) { return a + (b - a) * tt; };
    int r = static_cast<int>(lerp(c1[0], c2[0], t));
    int g = static_cast<int>(lerp(c1[1], c2[1], t));
    int b = static_cast<int>(lerp(c1[2], c2[2], t));
    r = std::clamp(r, 0, 255);
    g = std::clamp(g, 0, 255);
    b = std::clamp(b, 0, 255);
    return { static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b) };
}

// ---------------------------------------------------------------------------
// Terminal helpers
// ---------------------------------------------------------------------------
bool use_colors() {
    if (std::getenv("NO_COLOR")) return false;
    if (const char* fc = std::getenv("FORCE_COLOR")) {
        std::string_view sv(fc);
        if (!(sv.empty() || sv == "0" || sv == "false" || sv == "no")) return true;
    }
    if (const char* term = std::getenv("TERM"); term && std::string_view(term) == "dumb")
        return false;
    return isatty(STDOUT_FILENO) != 0;
}

int get_term_width() {
    struct winsize w{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0) return w.ws_col;
    if (const char* c = std::getenv("COLUMNS")) {
        int v = std::atoi(c);
        if (v > 0) return v;
    }
    return 80;
}

// ---------------------------------------------------------------------------
// UTF-8 utilities
// ---------------------------------------------------------------------------
inline size_t utf8_next(const std::string& s, size_t i) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80)           return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

void emit_fg(std::string& out, RGB3 c) {
    char buf[32];
    int n = std::snprintf(buf, sizeof(buf), "\033[38;2;%d;%d;%dm",
                          static_cast<int>(c[0]),
                          static_cast<int>(c[1]),
                          static_cast<int>(c[2]));
    out.append(buf, static_cast<size_t>(n));
}

// Python's `str.strip().split("\n")`
std::vector<std::string> split_lines(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    std::vector<std::string> lines;
    size_t start = b;
    for (size_t i = b; i <= e; ++i) {
        if (i == e || s[i] == '\n') {
            lines.push_back(s.substr(start, i - start));
            start = i + 1;
        }
    }
    return lines;
}

// ---------------------------------------------------------------------------
// rainbow() — faithful port of dh's rainbow()
// ---------------------------------------------------------------------------
void rainbow(const std::string& txt, bool colors) {
    auto lines = split_lines(txt);
    const size_t H = lines.size();
    if (H == 0) { std::cout << '\n'; return; }

    if (!colors) {
        for (const auto& line : lines) std::cout << line << '\n';
        return;
    }

    Palette palette = get_palette();
    std::string out;
    out.reserve(txt.size() * 3 + H * 8);

    for (size_t i = 0; i < H; ++i) {
        const std::string& line = lines[i];
        size_t W = 0;
        for (size_t k = 0; k < line.size(); k += utf8_next(line, k)) ++W;
        double denom = static_cast<double>(H) * 0.72 + static_cast<double>(W) * 0.44;

        size_t j = 0;
        for (size_t k = 0; k < line.size(); ) {
            size_t nb  = utf8_next(line, k);
            double raw = static_cast<double>(i) * 0.72 + static_cast<double>(j) * 0.44;
            double t   = raw / denom;
            double seg = t * static_cast<double>(palette.size() - 1);
            int    idx = static_cast<int>(seg);
            double t2  = seg - idx;
            RGB3 c1    = palette[idx];
            RGB3 c2    = palette[std::min<size_t>(idx + 1, palette.size() - 1)];
            RGB3 c     = blend(c1, c2, t2);
            emit_fg(out, c);
            out.append(line, k, nb);
            k += nb;
            ++j;
        }
        out += "\033[0m\n";
    }
    std::cout.write(out.data(), static_cast<std::streamsize>(out.size()));
    std::cout.flush();
}

// ---------------------------------------------------------------------------
// cprint(color=(r,g,b)) — one line of truecolor text
// ---------------------------------------------------------------------------
void cprint_fg(const std::string& text, RGB3 fg, bool colors) {
    if (colors) {
        std::cout << "\033[38;2;"
                  << static_cast<int>(fg[0]) << ';'
                  << static_cast<int>(fg[1]) << ';'
                  << static_cast<int>(fg[2]) << 'm';
    }
    std::cout << text;
    if (colors) std::cout << "\033[0m";
    std::cout << '\n';
}

// ---------------------------------------------------------------------------
// Minimal JSON parser (just enough for [{"quote": "...", "author": "..."}])
// ---------------------------------------------------------------------------
struct Quote { std::string quote, author; };

class JsonParser {
public:
    explicit JsonParser(std::string_view s) : s_(s) {}

    std::vector<Quote> parse_quotes() {
        std::vector<Quote> result;
        skip_ws();
        if (!consume('[')) return result;
        skip_ws();
        if (peek() == ']') { ++i_; return result; }
        while (true) {
            skip_ws();
            if (peek() != '{') break;
            auto obj = parse_object();
            Quote q;
            if (auto it = obj.find("quote");  it != obj.end()) q.quote  = it->second;
            if (auto it = obj.find("author"); it != obj.end()) q.author = it->second;
            result.push_back(std::move(q));
            skip_ws();
            if (!consume(',')) break;
        }
        return result;
    }

private:
    std::string_view s_;
    size_t i_ = 0;

    char peek() const { return i_ < s_.size() ? s_[i_] : '\0'; }
    void skip_ws() {
        while (i_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[i_]))) ++i_;
    }
    bool consume(char c) {
        skip_ws();
        if (peek() == c) { ++i_; return true; }
        return false;
    }

    std::string parse_string() {
        skip_ws();
        if (peek() != '"') return {};
        ++i_;
        std::string out;
        while (i_ < s_.size() && s_[i_] != '"') {
            char c = s_[i_++];
            if (c == '\\' && i_ < s_.size()) {
                char e = s_[i_++];
                switch (e) {
                    case '"':  out += '"';  break;
                    case '\\': out += '\\'; break;
                    case '/':  out += '/';  break;
                    case 'b':  out += '\b'; break;
                    case 'f':  out += '\f'; break;
                    case 'n':  out += '\n'; break;
                    case 'r':  out += '\r'; break;
                    case 't':  out += '\t'; break;
                    case 'u': {
                        if (i_ + 4 > s_.size()) break;
                        unsigned int cp = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = s_[i_++];
                            cp <<= 4;
                            if      (h >= '0' && h <= '9') cp |= static_cast<unsigned>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned>(h - 'A' + 10);
                        }
                        // surrogate pair
                        if (cp >= 0xD800 && cp <= 0xDBFF && i_ + 6 <= s_.size()
                            && s_[i_] == '\\' && s_[i_ + 1] == 'u') {
                            i_ += 2;
                            unsigned int lo = 0;
                            for (int k = 0; k < 4; ++k) {
                                char h = s_[i_++];
                                lo <<= 4;
                                if      (h >= '0' && h <= '9') lo |= static_cast<unsigned>(h - '0');
                                else if (h >= 'a' && h <= 'f') lo |= static_cast<unsigned>(h - 'a' + 10);
                                else if (h >= 'A' && h <= 'F') lo |= static_cast<unsigned>(h - 'A' + 10);
                            }
                            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: out += e;
                }
            } else {
                out += c;
            }
        }
        if (i_ < s_.size()) ++i_;  // closing quote
        return out;
    }

    static void append_utf8(std::string& out, unsigned int cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    void skip_value() {
        skip_ws();
        char c = peek();
        if (c == '"') { parse_string(); return; }
        if (c == '[' || c == '{') {
            char open  = c;
            char close = (c == '[') ? ']' : '}';
            int depth  = 0;
            while (i_ < s_.size()) {
                char ch = s_[i_];
                if (ch == '"') { parse_string(); continue; }
                if (ch == open)       ++depth;
                else if (ch == close) { --depth; ++i_; if (depth == 0) break; continue; }
                ++i_;
            }
            return;
        }
        while (i_ < s_.size()) {
            char ch = s_[i_];
            if (ch == ',' || ch == '}' || ch == ']'
                || std::isspace(static_cast<unsigned char>(ch))) break;
            ++i_;
        }
    }

    std::unordered_map<std::string, std::string> parse_object() {
        std::unordered_map<std::string, std::string> result;
        if (!consume('{')) return result;
        skip_ws();
        if (peek() == '}') { ++i_; return result; }
        while (true) {
            skip_ws();
            std::string key = parse_string();
            if (!consume(':')) break;
            skip_ws();
            if (peek() == '"') result[key] = parse_string();
            else                skip_value();
            skip_ws();
            if (!consume(',')) break;
        }
        skip_ws();
        consume('}');
        return result;
    }
};

// ---------------------------------------------------------------------------
// main — mirrors the Python driver
// ---------------------------------------------------------------------------
constexpr const char* DEFAULT_PATH = "/sdcard/data/quotes/quotes.json";

int run(const char* path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return 0;
    std::string content((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
    if (content.empty()) return 0;

    JsonParser parser(content);
    auto quotes = parser.parse_quotes();
    if (quotes.empty()) return 0;

    std::uniform_int_distribution<size_t> dist(0, quotes.size() - 1);
    const Quote& q = quotes[dist(rng())];

    const std::string quote_text  = q.quote.empty()  ? "No quote content." : q.quote;
    const std::string author_text = q.author.empty() ? "Unknown Author"    : q.author;

    const bool  colors = use_colors();
    const int   N      = get_term_width();

    // '─' (U+2500) = UTF-8 E2 94 80
    std::string sep;
    sep.reserve(static_cast<size_t>(N) * 3);
    for (int i = 0; i < N; ++i) sep += "\xE2\x94\x80";

    rainbow("\n" + sep + "\n", colors);                                   // top rule
    cprint_fg(quote_text, {62, 227, 240}, colors);                        // cyan quote
    cprint_fg(" \xE2\x80\x94 " + author_text, {206, 236, 131}, colors);   // green "— author"
    rainbow(sep + "\n", colors);                                          // bottom rule

    return 0;
}

} // namespace

int main(int argc, char** argv) {
    const char* path = (argc > 1) ? argv[1] : DEFAULT_PATH;
    return run(path);
}
