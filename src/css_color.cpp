#include "css_color.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace nordwind {
namespace {

struct Rgba {
    double r = 0, g = 0, b = 0, a = 1;
    bool ok = false;
};

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> split_top(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    int depth = 0;
    for (char c : s) {
        if (c == '(') ++depth;
        if (c == ')') --depth;
        if (c == sep && depth == 0) {
            out.push_back(trim(cur));
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    out.push_back(trim(cur));
    return out;
}

// Splits the inside of a colour function into arguments, accepting both the
// legacy comma syntax and the modern space/slash syntax.
std::vector<std::string> color_args(const std::string& body) {
    std::vector<std::string> out;
    if (body.find(',') != std::string::npos) {
        for (const std::string& piece : split_top(body, ',')) out.push_back(trim(piece));
        return out;
    }
    std::string cur;
    for (char c : body) {
        if (c == '/' || std::isspace(static_cast<unsigned char>(c))) {
            if (!trim(cur).empty()) out.push_back(trim(cur));
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!trim(cur).empty()) out.push_back(trim(cur));
    return out;
}

double clamp01(double v) { return std::min(1.0, std::max(0.0, v)); }

double num(const std::string& s, double fallback = 0.0) {
    if (s.empty()) return fallback;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str()) return fallback;
    return v;
}

// Percentages keep their reference value in the caller; this peels '%' off.
bool percent(const std::string& s, double& out) {
    std::string t = trim(s);
    if (!t.empty() && t.back() == '%') {
        out = num(t.substr(0, t.size() - 1)) / 100.0;
        return true;
    }
    return false;
}

bool angle_deg(const std::string& s, double& deg) {
    std::string t = lower(trim(s));
    if (t.empty()) return false;
    if (t.size() > 3 && t.compare(t.size() - 3, 3, "deg") == 0) {
        deg = num(t.substr(0, t.size() - 3));
        return true;
    }
    if (t.size() > 3 && t.compare(t.size() - 3, 3, "rad") == 0) {
        deg = num(t.substr(0, t.size() - 3)) * 180.0 / M_PI;
        return true;
    }
    if (t.size() > 4 && t.compare(t.size() - 4, 4, "turn") == 0) {
        deg = num(t.substr(0, t.size() - 4)) * 360.0;
        return true;
    }
    if (t.size() > 4 && t.compare(t.size() - 4, 4, "grad") == 0) {
        deg = num(t.substr(0, t.size() - 4)) * 0.9;
        return true;
    }
    deg = num(t);
    return true;
}

// ---- colour space conversions --------------------------------------------

double srgb_to_linear(double c) {
    return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}

double linear_to_srgb(double c) {
    return c <= 0.0031308 ? c * 12.92 : 1.055 * std::pow(c, 1.0 / 2.4) - 0.055;
}

Rgba hsl_to_rgb(double h, double s, double l, double a) {
    Rgba out;
    h = std::fmod(h, 360.0);
    if (h < 0) h += 360.0;
    auto f = [&](double n) {
        const double k = std::fmod(n + h / 30.0, 12.0);
        const double am = s * std::min(l, 1 - l);
        return l - am * std::max(-1.0, std::min({k - 3, 9 - k, 1.0}));
    };
    out.r = f(0);
    out.g = f(8);
    out.b = f(4);
    out.a = a;
    out.ok = true;
    return out;
}

Rgba hwb_to_rgb(double h, double w, double bl, double a) {
    if (w + bl >= 1) {
        const double gray = w / (w + bl);
        return {gray, gray, gray, a, true};
    }
    const Rgba base = hsl_to_rgb(h, 1.0, 0.5, a);
    auto mix = [&](double c) { return c * (1 - w - bl) + w; };
    return {mix(base.r), mix(base.g), mix(base.b), a, true};
}

// CIE Lab (D50) -> sRGB.
Rgba lab_to_rgb(double L, double A, double B, double alpha) {
    const double fy = (L + 16.0) / 116.0;
    const double fx = fy + A / 500.0;
    const double fz = fy - B / 200.0;
    auto finv = [](double t) {
        const double e = 6.0 / 29.0;
        return t > e ? t * t * t : 3 * e * e * (t - 4.0 / 29.0);
    };
    // D50 white point
    const double Xn = 0.3457 / 0.3585, Yn = 1.0, Zn = (1.0 - 0.3457 - 0.3585) / 0.3585;
    double X = finv(fx) * Xn, Y = finv(fy) * Yn, Z = finv(fz) * Zn;
    // Bradford-adapted D50 -> D65
    double xd = 0.9555766 * X - 0.0230393 * Y + 0.0631636 * Z;
    double yd = -0.0282895 * X + 1.0099416 * Y + 0.0210077 * Z;
    double zd = 0.0122982 * X - 0.0204830 * Y + 1.3299098 * Z;
    Rgba out;
    out.r = clamp01(linear_to_srgb(3.2404542 * xd - 1.5371385 * yd - 0.4985314 * zd));
    out.g = clamp01(linear_to_srgb(-0.9692660 * xd + 1.8760108 * yd + 0.0415560 * zd));
    out.b = clamp01(linear_to_srgb(0.0556434 * xd - 0.2040259 * yd + 1.0572252 * zd));
    out.a = alpha;
    out.ok = true;
    return out;
}

// OKLab / OKLCH -> sRGB.
Rgba oklab_to_rgb(double L, double A, double B, double alpha) {
    const double l_ = L + 0.3963377774 * A + 0.2158037573 * B;
    const double m_ = L - 0.1055613458 * A - 0.0638541728 * B;
    const double s_ = L - 0.0894841775 * A - 1.2914855480 * B;
    const double l = l_ * l_ * l_, m = m_ * m_ * m_, s = s_ * s_ * s_;
    Rgba out;
    out.r = clamp01(linear_to_srgb(+4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s));
    out.g = clamp01(linear_to_srgb(-1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s));
    out.b = clamp01(linear_to_srgb(-0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s));
    out.a = alpha;
    out.ok = true;
    return out;
}

Rgba to_oklab(const Rgba& c) {
    const double l = srgb_to_linear(c.r), m = srgb_to_linear(c.g), s = srgb_to_linear(c.b);
    const double l_ = std::cbrt(0.4122214708 * l + 0.5363325363 * m + 0.0514459929 * s);
    const double m_ = std::cbrt(0.2119034982 * l + 0.6806995451 * m + 0.1073969566 * s);
    const double s_ = std::cbrt(0.0883024619 * l + 0.2817188376 * m + 0.6299787005 * s);
    return {0.2104542553 * l_ + 0.7936177850 * m_ - 0.0040720468 * s_,
            1.9779984951 * l_ - 2.4285922050 * m_ + 0.4505937099 * s_,
            0.0259040371 * l_ + 0.7827717662 * m_ - 0.8086757660 * s_, c.a, true};
}

// ---- relative colours -----------------------------------------------------
// `oklch(from <base> l c h / a)` and the oklab/rgb equivalents. A keyword
// component (`l c h`, `l a b`, `r g b`) is taken from the base colour, a
// literal overrides it. Bootstrap 6 builds every box-shadow this way
// (`oklch(from var(--bs-sc) l c h / calc(.04 * …))`), so without it the layer
// colour fails to parse and the shadow falls back to flat black.

Rgba parse(const std::string& value, int depth);

// Depth-aware split of the relative body on `/` and whitespace, so a nested
// colour function such as `oklch(56% .26 288)` stays one token.
std::vector<std::string> rel_parts(const std::string& body) {
    std::vector<std::string> out;
    std::string cur;
    int depth = 0;
    for (char c : body) {
        if (c == '(') ++depth;
        if (c == ')') --depth;
        if (depth == 0 && (c == '/' || std::isspace(static_cast<unsigned char>(c)))) {
            if (!trim(cur).empty()) out.push_back(trim(cur));
            cur.clear();
            if (c == '/') out.push_back("/");
            continue;
        }
        cur.push_back(c);
    }
    if (!trim(cur).empty()) out.push_back(trim(cur));
    return out;
}

// Numbers, `%`, `*`, `/`, `+`, `-` and parentheses: enough for
// `calc(.04 * var(--x, 1))`, which is all a shadow alpha ever needs.
double rel_factor(const std::string& s, size_t& i);

double rel_product(const std::string& s, size_t& i) {
    double v = rel_factor(s, i);
    for (;;) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i >= s.size() || (s[i] != '*' && s[i] != '/')) return v;
        const char op = s[i++];
        const double rhs = rel_factor(s, i);
        v = op == '*' ? v * rhs : (rhs != 0.0 ? v / rhs : 0.0);
    }
}

double rel_sum(const std::string& s, size_t& i) {
    double v = rel_product(s, i);
    for (;;) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i >= s.size() || (s[i] != '+' && s[i] != '-')) return v;
        const char op = s[i++];
        const double rhs = rel_product(s, i);
        v = op == '+' ? v + rhs : v - rhs;
    }
}

double rel_factor(const std::string& s, size_t& i) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i < s.size() && s[i] == '(') {
        ++i;
        const double v = rel_sum(s, i);
        if (i < s.size() && s[i] == ')') ++i;
        return v;
    }
    const size_t start = i;
    while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.' ||
                            ((s[i] == '-' || s[i] == '+') && i == start)))
        ++i;
    const double v = i > start ? std::atof(s.substr(start, i - start).c_str()) : 0.0;
    if (i < s.size() && s[i] == '%') {
        ++i;
        return v / 100.0;
    }
    return v;
}

// The alpha slot: a bare number, a percentage, or calc().
double rel_alpha(const std::string& raw) {
    std::string s = trim(raw);
    if (s.empty()) return 1.0;
    if (s.rfind("calc(", 0) == 0 && s.back() == ')') s = s.substr(5, s.size() - 6);
    size_t i = 0;
    return clamp01(rel_sum(s, i));
}

Rgba parse_relative(const std::string& fn, const std::string& body, int depth) {
    const std::vector<std::string> parts = rel_parts(body);
    if (parts.size() < 4) return {};
    const Rgba base = parse(parts[0], depth + 1);
    if (!base.ok) return {};
    double alpha = base.a;
    for (size_t k = 4; k + 1 < parts.size(); ++k) {
        if (parts[k] == "/") {
            alpha = rel_alpha(parts[k + 1]);
            break;
        }
    }
    const bool is_rgb = fn == "rgb" || fn == "rgba";
    if (is_rgb) {
        auto chan = [&](const std::string& t, char key, double from_base) {
            if (t.size() == 1 && t[0] == key) return from_base;
            double pct = 0;
            if (percent(t, pct)) return pct * 255.0;
            return num(t);
        };
        // Base channels as 0..255, like the legacy rgb() numbers.
        return Rgba{clamp01(chan(parts[1], 'r', base.r * 255.0) / 255.0),
                    clamp01(chan(parts[2], 'g', base.g * 255.0) / 255.0),
                    clamp01(chan(parts[3], 'b', base.b * 255.0) / 255.0),
                    clamp01(alpha), true};
    }
    if (fn != "oklab" && fn != "oklch") return {};
    const Rgba lab = to_oklab(base);            // .r/.g/.b hold L/A/B
    const double base_c = std::hypot(lab.g, lab.b);
    const double base_h = std::atan2(lab.b, lab.g) * 180.0 / M_PI;
    double L = lab.r, A = lab.g, B = lab.b;
    auto comp = [](const std::string& t, char key, double from_base, double pct_scale) {
        if (t.size() == 1 && t[0] == key) return from_base;
        double pct = 0;
        if (percent(t, pct)) return pct * pct_scale;
        return num(t);
    };
    if (fn == "oklab") {
        L = comp(parts[1], 'l', L, 1.0);
        A = comp(parts[2], 'a', A, 0.4);
        B = comp(parts[3], 'b', B, 0.4);
    } else {
        L = comp(parts[1], 'l', L, 1.0);
        const double C = comp(parts[2], 'c', base_c, 0.4);
        const double H = comp(parts[3], 'h', base_h, 360.0);
        A = C * std::cos(H * M_PI / 180.0);
        B = C * std::sin(H * M_PI / 180.0);
    }
    return oklab_to_rgb(L, A, B, clamp01(alpha));
}

// ---- named colours --------------------------------------------------------

const std::map<std::string, Rgba>& named_table() {
    static const std::map<std::string, Rgba> table = {
        {"aliceblue", {0.941176, 0.972549, 1.0, 1, true}},
        {"antiquewhite", {0.980392, 0.921569, 0.843137, 1, true}},
        {"aqua", {0.0, 1.0, 1.0, 1, true}},
        {"aquamarine", {0.498039, 1.0, 0.831373, 1, true}},
        {"azure", {0.941176, 1.0, 1.0, 1, true}},
        {"beige", {0.960784, 0.960784, 0.862745, 1, true}},
        {"bisque", {1.0, 0.894118, 0.768627, 1, true}},
        {"black", {0.0, 0.0, 0.0, 1, true}},
        {"blanchedalmond", {1.0, 0.921569, 0.803922, 1, true}},
        {"blue", {0.0, 0.0, 1.0, 1, true}},
        {"blueviolet", {0.541176, 0.168627, 0.886275, 1, true}},
        {"brown", {0.647059, 0.164706, 0.164706, 1, true}},
        {"burlywood", {0.870588, 0.721569, 0.529412, 1, true}},
        {"cadetblue", {0.372549, 0.619608, 0.627451, 1, true}},
        {"chartreuse", {0.498039, 1.0, 0.0, 1, true}},
        {"chocolate", {0.823529, 0.411765, 0.117647, 1, true}},
        {"coral", {1.0, 0.498039, 0.313725, 1, true}},
        {"cornflowerblue", {0.392157, 0.584314, 0.929412, 1, true}},
        {"cornsilk", {1.0, 0.972549, 0.862745, 1, true}},
        {"crimson", {0.862745, 0.078431, 0.235294, 1, true}},
        {"cyan", {0.0, 1.0, 1.0, 1, true}},
        {"darkblue", {0.0, 0.0, 0.545098, 1, true}},
        {"darkcyan", {0.0, 0.545098, 0.545098, 1, true}},
        {"darkgoldenrod", {0.721569, 0.52549, 0.043137, 1, true}},
        {"darkgray", {0.662745, 0.662745, 0.662745, 1, true}},
        {"darkgreen", {0.0, 0.392157, 0.0, 1, true}},
        {"darkgrey", {0.662745, 0.662745, 0.662745, 1, true}},
        {"darkkhaki", {0.741176, 0.717647, 0.419608, 1, true}},
        {"darkmagenta", {0.545098, 0.0, 0.545098, 1, true}},
        {"darkolivegreen", {0.333333, 0.419608, 0.184314, 1, true}},
        {"darkorange", {1.0, 0.54902, 0.0, 1, true}},
        {"darkorchid", {0.6, 0.196078, 0.8, 1, true}},
        {"darkred", {0.545098, 0.0, 0.0, 1, true}},
        {"darksalmon", {0.913725, 0.588235, 0.478431, 1, true}},
        {"darkseagreen", {0.560784, 0.737255, 0.560784, 1, true}},
        {"darkslateblue", {0.282353, 0.239216, 0.545098, 1, true}},
        {"darkslategray", {0.184314, 0.309804, 0.309804, 1, true}},
        {"darkslategrey", {0.184314, 0.309804, 0.309804, 1, true}},
        {"darkturquoise", {0.0, 0.807843, 0.819608, 1, true}},
        {"darkviolet", {0.580392, 0.0, 0.827451, 1, true}},
        {"deeppink", {1.0, 0.078431, 0.576471, 1, true}},
        {"deepskyblue", {0.0, 0.74902, 1.0, 1, true}},
        {"dimgray", {0.411765, 0.411765, 0.411765, 1, true}},
        {"dimgrey", {0.411765, 0.411765, 0.411765, 1, true}},
        {"dodgerblue", {0.117647, 0.564706, 1.0, 1, true}},
        {"firebrick", {0.698039, 0.133333, 0.133333, 1, true}},
        {"floralwhite", {1.0, 0.980392, 0.941176, 1, true}},
        {"forestgreen", {0.133333, 0.545098, 0.133333, 1, true}},
        {"fuchsia", {1.0, 0.0, 1.0, 1, true}},
        {"gainsboro", {0.862745, 0.862745, 0.862745, 1, true}},
        {"ghostwhite", {0.972549, 0.972549, 1.0, 1, true}},
        {"gold", {1.0, 0.843137, 0.0, 1, true}},
        {"goldenrod", {0.854902, 0.647059, 0.12549, 1, true}},
        {"gray", {0.501961, 0.501961, 0.501961, 1, true}},
        {"green", {0.0, 0.501961, 0.0, 1, true}},
        {"greenyellow", {0.678431, 1.0, 0.184314, 1, true}},
        {"grey", {0.501961, 0.501961, 0.501961, 1, true}},
        {"honeydew", {0.941176, 1.0, 0.941176, 1, true}},
        {"hotpink", {1.0, 0.411765, 0.705882, 1, true}},
        {"indianred", {0.803922, 0.360784, 0.360784, 1, true}},
        {"indigo", {0.294118, 0.0, 0.509804, 1, true}},
        {"ivory", {1.0, 1.0, 0.941176, 1, true}},
        {"khaki", {0.941176, 0.901961, 0.54902, 1, true}},
        {"lavender", {0.901961, 0.901961, 0.980392, 1, true}},
        {"lavenderblush", {1.0, 0.941176, 0.960784, 1, true}},
        {"lawngreen", {0.486275, 0.988235, 0.0, 1, true}},
        {"lemonchiffon", {1.0, 0.980392, 0.803922, 1, true}},
        {"lightblue", {0.678431, 0.847059, 0.901961, 1, true}},
        {"lightcoral", {0.941176, 0.501961, 0.501961, 1, true}},
        {"lightcyan", {0.878431, 1.0, 1.0, 1, true}},
        {"lightgoldenrodyellow", {0.980392, 0.980392, 0.823529, 1, true}},
        {"lightgray", {0.827451, 0.827451, 0.827451, 1, true}},
        {"lightgreen", {0.564706, 0.933333, 0.564706, 1, true}},
        {"lightgrey", {0.827451, 0.827451, 0.827451, 1, true}},
        {"lightpink", {1.0, 0.713725, 0.756863, 1, true}},
        {"lightsalmon", {1.0, 0.627451, 0.478431, 1, true}},
        {"lightseagreen", {0.12549, 0.698039, 0.666667, 1, true}},
        {"lightskyblue", {0.529412, 0.807843, 0.980392, 1, true}},
        {"lightslategray", {0.466667, 0.533333, 0.6, 1, true}},
        {"lightslategrey", {0.466667, 0.533333, 0.6, 1, true}},
        {"lightsteelblue", {0.690196, 0.768627, 0.870588, 1, true}},
        {"lightyellow", {1.0, 1.0, 0.878431, 1, true}},
        {"lime", {0.0, 1.0, 0.0, 1, true}},
        {"limegreen", {0.196078, 0.803922, 0.196078, 1, true}},
        {"linen", {0.980392, 0.941176, 0.901961, 1, true}},
        {"magenta", {1.0, 0.0, 1.0, 1, true}},
        {"maroon", {0.501961, 0.0, 0.0, 1, true}},
        {"mediumaquamarine", {0.4, 0.803922, 0.666667, 1, true}},
        {"mediumblue", {0.0, 0.0, 0.803922, 1, true}},
        {"mediumorchid", {0.729412, 0.333333, 0.827451, 1, true}},
        {"mediumpurple", {0.576471, 0.439216, 0.858824, 1, true}},
        {"mediumseagreen", {0.235294, 0.701961, 0.443137, 1, true}},
        {"mediumslateblue", {0.482353, 0.407843, 0.933333, 1, true}},
        {"mediumspringgreen", {0.0, 0.980392, 0.603922, 1, true}},
        {"mediumturquoise", {0.282353, 0.819608, 0.8, 1, true}},
        {"mediumvioletred", {0.780392, 0.082353, 0.521569, 1, true}},
        {"midnightblue", {0.098039, 0.098039, 0.439216, 1, true}},
        {"mintcream", {0.960784, 1.0, 0.980392, 1, true}},
        {"mistyrose", {1.0, 0.894118, 0.882353, 1, true}},
        {"moccasin", {1.0, 0.894118, 0.709804, 1, true}},
        {"navajowhite", {1.0, 0.870588, 0.678431, 1, true}},
        {"navy", {0.0, 0.0, 0.501961, 1, true}},
        {"oldlace", {0.992157, 0.960784, 0.901961, 1, true}},
        {"olive", {0.501961, 0.501961, 0.0, 1, true}},
        {"olivedrab", {0.419608, 0.556863, 0.137255, 1, true}},
        {"orange", {1.0, 0.647059, 0.0, 1, true}},
        {"orangered", {1.0, 0.270588, 0.0, 1, true}},
        {"orchid", {0.854902, 0.439216, 0.839216, 1, true}},
        {"palegoldenrod", {0.933333, 0.909804, 0.666667, 1, true}},
        {"palegreen", {0.596078, 0.984314, 0.596078, 1, true}},
        {"paleturquoise", {0.686275, 0.933333, 0.933333, 1, true}},
        {"palevioletred", {0.858824, 0.439216, 0.576471, 1, true}},
        {"papayawhip", {1.0, 0.937255, 0.835294, 1, true}},
        {"peachpuff", {1.0, 0.854902, 0.72549, 1, true}},
        {"peru", {0.803922, 0.521569, 0.247059, 1, true}},
        {"pink", {1.0, 0.752941, 0.796078, 1, true}},
        {"plum", {0.866667, 0.627451, 0.866667, 1, true}},
        {"powderblue", {0.690196, 0.878431, 0.901961, 1, true}},
        {"purple", {0.501961, 0.0, 0.501961, 1, true}},
        {"rebeccapurple", {0.4, 0.2, 0.6, 1, true}},
        {"red", {1.0, 0.0, 0.0, 1, true}},
        {"rosybrown", {0.737255, 0.560784, 0.560784, 1, true}},
        {"royalblue", {0.254902, 0.411765, 0.882353, 1, true}},
        {"saddlebrown", {0.545098, 0.270588, 0.07451, 1, true}},
        {"salmon", {0.980392, 0.501961, 0.447059, 1, true}},
        {"sandybrown", {0.956863, 0.643137, 0.376471, 1, true}},
        {"seagreen", {0.180392, 0.545098, 0.341176, 1, true}},
        {"seashell", {1.0, 0.960784, 0.933333, 1, true}},
        {"sienna", {0.627451, 0.321569, 0.176471, 1, true}},
        {"silver", {0.752941, 0.752941, 0.752941, 1, true}},
        {"skyblue", {0.529412, 0.807843, 0.921569, 1, true}},
        {"slateblue", {0.415686, 0.352941, 0.803922, 1, true}},
        {"slategray", {0.439216, 0.501961, 0.564706, 1, true}},
        {"slategrey", {0.439216, 0.501961, 0.564706, 1, true}},
        {"snow", {1.0, 0.980392, 0.980392, 1, true}},
        {"springgreen", {0.0, 1.0, 0.498039, 1, true}},
        {"steelblue", {0.27451, 0.509804, 0.705882, 1, true}},
        {"tan", {0.823529, 0.705882, 0.54902, 1, true}},
        {"teal", {0.0, 0.501961, 0.501961, 1, true}},
        {"thistle", {0.847059, 0.74902, 0.847059, 1, true}},
        {"tomato", {1.0, 0.388235, 0.278431, 1, true}},
        {"turquoise", {0.25098, 0.878431, 0.815686, 1, true}},
        {"violet", {0.933333, 0.509804, 0.933333, 1, true}},
        {"wheat", {0.960784, 0.870588, 0.701961, 1, true}},
        {"white", {1.0, 1.0, 1.0, 1, true}},
        {"whitesmoke", {0.960784, 0.960784, 0.960784, 1, true}},
        {"yellow", {1.0, 1.0, 0.0, 1, true}},
        {"yellowgreen", {0.603922, 0.803922, 0.196078, 1, true}},
        {"transparent", {0.0, 0.0, 0.0, 0, true}},
    };
    return table;
}

Rgba parse(const std::string& raw, int depth);

// color-mix(in <space>, <color> <pct>?, <color> <pct>?)
Rgba parse_color_mix(const std::string& body, int depth) {
    std::vector<std::string> parts = split_top(body, ',');
    if (parts.size() < 3) return {};
    std::string space = lower(trim(parts[0]));
    if (space.rfind("in ", 0) == 0) space = trim(space.substr(3));
    auto component = [&](const std::string& piece, Rgba& c, double& pct) {
        // Split on whitespace at paren depth 0 so `oklch(60% .02 245)` stays one
        // token — color functions carry their own spaces.
        std::vector<std::string> toks;
        std::string cur;
        int depth2 = 0;
        for (char ch : piece) {
            if (ch == '(') ++depth2;
            if (ch == ')') --depth2;
            if (std::isspace(static_cast<unsigned char>(ch)) && depth2 == 0) {
                if (!cur.empty()) toks.push_back(cur);
                cur.clear();
                continue;
            }
            cur.push_back(ch);
        }
        if (!cur.empty()) toks.push_back(cur);
        if (toks.empty()) return;
        std::string color_text = toks[0];
        for (size_t i = 1; i < toks.size(); ++i) {
            if (toks[i].find("var(") == 0) color_text += " " + toks[i];
        }
        c = parse(color_text, depth + 1);
        pct = -1;
        for (size_t i = 1; i < toks.size(); ++i) {
            if (!toks[i].empty() && toks[i].back() == '%') pct = num(toks[i].substr(0, toks[i].size() - 1)) / 100.0;
        }
    };
    Rgba a, b;
    double pa = -1, pb = -1;
    component(parts[1], a, pa);
    component(parts[2], b, pb);
    if (!a.ok || !b.ok) return {};
    if (pa < 0 && pb < 0) { pa = pb = 0.5; }
    else if (pa < 0) { pa = 1.0 - pb; }
    else if (pb < 0) { pb = 1.0 - pa; }
    const double total = pa + pb;
    if (total <= 0) return {};
    const double wa = pa / total, wb = pb / total;
    Rgba out;
    out.ok = true;
    out.a = a.a * wa + b.a * wb;
    if (out.a <= 0) {
        out.r = out.g = out.b = 0;
        return out;
    }
    // Mix premultiplied: colour channels are weighted by their own alpha, then
    // divided back out by the result alpha. Without this, mixing with
    // `transparent` (whose channels are 0,0,0) pulls the result toward black
    // instead of keeping the opaque colour's hue at reduced alpha.
    auto premul_mix = [&](double ca, double cb, double aa, double ab) {
        return (ca * aa * wa + cb * ab * wb) / out.a;
    };
    if (space == "oklab" || space == "oklch") {
        const Rgba oa = to_oklab(a), ob = to_oklab(b);
        out = oklab_to_rgb(premul_mix(oa.r, ob.r, a.a, b.a), premul_mix(oa.g, ob.g, a.a, b.a),
                           premul_mix(oa.b, ob.b, a.a, b.a), out.a);
    } else {
        out.r = premul_mix(a.r, b.r, a.a, b.a);
        out.g = premul_mix(a.g, b.g, a.a, b.a);
        out.b = premul_mix(a.b, b.b, a.a, b.a);
    }
    return out;
}

Rgba parse(const std::string& raw, int depth) {
    if (depth > 6) return {};
    const std::string s = lower(trim(raw));
    if (s.empty()) return {};

    if (s[0] == '#') {
        const std::string hex = s.substr(1);
        auto nib = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            return -1;
        };
        auto value = [&](size_t i) {
            const int hi = nib(hex[i]), lo = nib(hex[i + 1]);
            return (hi < 0 || lo < 0) ? -1.0 : (hi * 16 + lo) / 255.0;
        };
        if (hex.size() == 3 || hex.size() == 4) {
            const int r = nib(hex[0]), g = nib(hex[1]), b = nib(hex[2]);
            if (r < 0 || g < 0 || b < 0) return {};
            Rgba c{r / 15.0, g / 15.0, b / 15.0, 1.0, true};
            if (hex.size() == 4) {
                const int a = nib(hex[3]);
                if (a < 0) return {};
                c.a = a / 15.0;
            }
            return c;
        }
        if (hex.size() == 6 || hex.size() == 8) {
            Rgba c{value(0), value(2), value(4), 1.0, true};
            if (c.r < 0 || c.g < 0 || c.b < 0) return {};
            if (hex.size() == 8) {
                const double av = value(6);
                if (av < 0) return {};
                c.a = av;
            }
            return c;
        }
        return {};
    }

    const size_t open = s.find('(');
    if (open == std::string::npos) {
        auto it = named_table().find(s);
        if (it != named_table().end()) return it->second;
        return {};
    }
    const size_t close = s.rfind(')');
    const std::string fn = trim(s.substr(0, open));
    const std::string body = s.substr(open + 1, close == std::string::npos ? std::string::npos : close - open - 1);

    if (fn == "light-dark") {
        // We always render the light scheme, so the first argument wins.
        const std::vector<std::string> parts = split_top(body, ',');
        if (parts.empty()) return {};
        return parse(parts[0], depth + 1);
    }
    if (fn == "color-mix") return parse_color_mix(body, depth);
    if (body.rfind("from ", 0) == 0) return parse_relative(fn, body.substr(5), depth);
    if (trim(body).rfind("from ", 0) == 0) return parse_relative(fn, trim(body).substr(5), depth);

    std::vector<std::string> args = color_args(body);
    if (args.empty()) return {};

    if (fn == "rgb" || fn == "rgba") {
        if (args.size() < 3) return {};
        Rgba c;
        auto channel = [](const std::string& t) {
            double v;
            if (percent(t, v)) return v;
            return num(t) / 255.0;
        };
        c.r = clamp01(channel(args[0]));
        c.g = clamp01(channel(args[1]));
        c.b = clamp01(channel(args[2]));
        c.ok = true;
        if (args.size() >= 4) {
            double a;
            if (percent(args[3], a)) c.a = clamp01(a);
            else c.a = clamp01(num(args[3]));
        }
        return c;
    }
    if (fn == "hsl" || fn == "hsla") {
        if (args.size() < 3) return {};
        double h = 0;
        angle_deg(args[0], h);
        double sat = 0, li = 0;
        if (!percent(args[1], sat)) sat = num(args[1]) / 100.0;
        if (!percent(args[2], li)) li = num(args[2]) / 100.0;
        double a = 1.0;
        if (args.size() >= 4) {
            if (!percent(args[3], a)) a = num(args[3]);
        }
        return hsl_to_rgb(h, clamp01(sat), clamp01(li), clamp01(a));
    }
    if (fn == "hwb") {
        double h = 0, w = 0, bl = 0, a = 1.0;
        if (args.size() >= 3) {
            angle_deg(args[0], h);
            if (!percent(args[1], w)) w = num(args[1]) / 100.0;
            if (!percent(args[2], bl)) bl = num(args[2]) / 100.0;
            if (args.size() >= 4) {
                if (!percent(args[3], a)) a = num(args[3]);
            }
        }
        return hwb_to_rgb(h, clamp01(w), clamp01(bl), clamp01(a));
    }
    if (fn == "lab" || fn == "lch") {
        if (args.size() < 3) return {};
        double Lpct = 0;
        const double L = percent(args[0], Lpct) ? Lpct * 100.0 : num(args[0]);
        double A = 0, B = 0;
        if (fn == "lab") {
            A = num(args[1]);
            B = num(args[2]);
        } else {
            const double C = num(args[1]);
            double h = 0;
            angle_deg(args[2], h);
            A = C * std::cos(h * M_PI / 180.0);
            B = C * std::sin(h * M_PI / 180.0);
        }
        double a = 1.0;
        if (args.size() >= 4) {
            if (!percent(args[3], a)) a = num(args[3]);
        }
        return lab_to_rgb(L, A, B, clamp01(a));
    }
    if (fn == "oklab" || fn == "oklch") {
        if (args.size() < 3) return {};
        double L;
        if (!percent(args[0], L)) L = num(args[0]);
        double A = 0, B = 0;
        // oklab/oklch components are already in their native scale (L 0..1,
        // a/b/chroma ~-0.4..0.4); only a percentage needs the 0.4 scale factor.
        // Scaling plain numbers by 0.4 too washed every oklch colour out.
        if (fn == "oklab") {
            double pct_a = 0, pct_b = 0;
            A = percent(args[1], pct_a) ? pct_a * 0.4 : num(args[1]);
            B = percent(args[2], pct_b) ? pct_b * 0.4 : num(args[2]);
        } else {
            double C = 0, pct_c = 0;
            C = percent(args[1], pct_c) ? pct_c * 0.4 : num(args[1]);
            double h = 0;
            angle_deg(args[2], h);
            A = C * std::cos(h * M_PI / 180.0);
            B = C * std::sin(h * M_PI / 180.0);
        }
        double a = 1.0;
        if (args.size() >= 4) {
            if (!percent(args[3], a)) a = num(args[3]);
        }
        return oklab_to_rgb(L, A, B, clamp01(a));
    }
    if (fn == "color") {
        // color(srgb r g b / a), color(display-p3 ...)
        if (args.size() < 4) return {};
        Rgba c;
        c.r = clamp01(num(args[1]));
        c.g = clamp01(num(args[2]));
        c.b = clamp01(num(args[3]));
        c.ok = true;
        if (args.size() >= 5) {
            double a = 1.0;
            if (!percent(args[4], a)) a = num(args[4]);
            c.a = clamp01(a);
        }
        return c;
    }
    return {};
}

}  // namespace

bool css_color(const std::string& value, double& r, double& g, double& b, double& a) {
    const Rgba c = parse(value, 0);
    if (!c.ok) return false;
    r = c.r;
    g = c.g;
    b = c.b;
    a = c.a;
    return true;
}

bool css_named_color(const std::string& name, double& r, double& g, double& b) {
    auto it = named_table().find(lower(trim(name)));
    if (it == named_table().end()) return false;
    r = it->second.r;
    g = it->second.g;
    b = it->second.b;
    return true;
}

}  // namespace nordwind
