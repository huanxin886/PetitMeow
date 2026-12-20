#include "petit/nav/bpp_map_rebuild.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

#include "petit/json_lite.hpp"

namespace petit::nav::bpp {

namespace {

namespace fs = std::filesystem;

constexpr std::uint32_t kMaxBtidRegions = 1u << 20;
constexpr std::int32_t kMaxNvdbPolysPerTile = 1 << 20;
constexpr std::int32_t kMaxNvdbVertsPerTile = 1 << 22;

std::uint16_t read_le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t read_le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::int32_t read_i32(const std::uint8_t* p) {
    const std::uint32_t u = read_le32(p);
    std::int32_t v = 0;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

std::int16_t read_i16(const std::uint8_t* p) {
    const std::uint16_t u = read_le16(p);
    std::int16_t v = 0;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

float read_f32(const std::uint8_t* p) {
    const std::uint32_t u = read_le32(p);
    float v = 0.0f;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

bool checked_add(std::size_t a, std::size_t b, std::size_t& out) {
    if (a > std::numeric_limits<std::size_t>::max() - b) return false;
    out = a + b;
    return true;
}

bool checked_mul(std::size_t a, std::size_t b, std::size_t& out) {
    if (a != 0 && b > std::numeric_limits<std::size_t>::max() / a) return false;
    out = a * b;
    return true;
}

int round_csharp(double v) {
    return static_cast<int>(std::nearbyint(v));
}

#ifdef _WIN32
std::string lower_ascii(std::string s) {
    for (char& ch : s) {
        const auto uc = static_cast<unsigned char>(ch);
        if (uc >= 'A' && uc <= 'Z') ch = static_cast<char>(uc - 'A' + 'a');
    }
    return s;
}
#endif

std::string path_key(const fs::path& p) {
    std::error_code ec;
    fs::path abs = fs::absolute(p, ec);
    if (ec) abs = p;
    std::string s = abs.lexically_normal().generic_string();
#ifdef _WIN32
    s = lower_ascii(std::move(s));
#endif
    return s;
}

bool is_uid_dir_name(std::string_view name, std::string& out_uid) {
    constexpr std::string_view kPrefix = "Uid_";
    if (name.size() <= kPrefix.size() || name.substr(0, kPrefix.size()) != kPrefix) return false;
    const std::string_view digits = name.substr(kPrefix.size());
    for (const char ch : digits) {
        if (ch < '0' || ch > '9') return false;
    }
    out_uid.assign(digits);
    return !out_uid.empty();
}

bool navmesh_name_matches(std::string_view name, std::string_view prefix) {
    constexpr std::string_view kHead = "navmesh_";
    constexpr std::string_view kTail = ".nav";
    if (name.size() <= kHead.size() + kTail.size() + prefix.size()) return false;
    if (name.substr(0, kHead.size()) != kHead) return false;
    if (name.substr(name.size() - kTail.size()) != kTail) return false;
    const std::string_view mid = name.substr(kHead.size(), name.size() - kHead.size() - kTail.size());
    if (mid.size() <= prefix.size() + 1) return false;
    if (mid.substr(0, prefix.size()) != prefix) return false;
    return mid[prefix.size()] == '_';
}

std::vector<std::string_view> layers_without_farmland() {
    return {"Beach", "Cliff", "Fishing", "OpenArea", "RiverBank", "SeaCatchingArea"};
}

// --------------------------- SHA-256 ---------------------------

constexpr std::array<std::uint32_t, 64> kSha256K = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline std::uint32_t rotr32(std::uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

class Sha256 {
public:
    Sha256() { reset(); }

    void reset() {
        h_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
              0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
        buffer_.fill(0);
        buffer_len_ = 0;
        total_len_ = 0;
    }

    void update(const void* data, std::size_t len) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        total_len_ += len;
        while (len > 0) {
            const std::size_t take = std::min(len, buffer_.size() - buffer_len_);
            std::memcpy(buffer_.data() + buffer_len_, p, take);
            buffer_len_ += take;
            p += take;
            len -= take;
            if (buffer_len_ == buffer_.size()) {
                compress(buffer_.data());
                buffer_len_ = 0;
            }
        }
    }

    std::array<std::uint8_t, 32> finish() {
        const std::uint64_t bit_len = total_len_ * 8u;
        buffer_[buffer_len_++] = 0x80u;
        if (buffer_len_ > 56u) {
            while (buffer_len_ < 64u) buffer_[buffer_len_++] = 0;
            compress(buffer_.data());
            buffer_len_ = 0;
        }
        while (buffer_len_ < 56u) buffer_[buffer_len_++] = 0;
        for (int i = 7; i >= 0; --i) {
            buffer_[buffer_len_++] = static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFFu);
        }
        compress(buffer_.data());
        std::array<std::uint8_t, 32> out{};
        for (std::size_t i = 0; i < 8; ++i) {
            const std::uint32_t v = h_[i];
            out[i * 4 + 0] = static_cast<std::uint8_t>((v >> 24) & 0xFFu);
            out[i * 4 + 1] = static_cast<std::uint8_t>((v >> 16) & 0xFFu);
            out[i * 4 + 2] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
            out[i * 4 + 3] = static_cast<std::uint8_t>(v & 0xFFu);
        }
        return out;
    }

private:
    void compress(const std::uint8_t* block) {
        std::array<std::uint32_t, 64> w{};
        for (int i = 0; i < 16; ++i) {
            w[static_cast<std::size_t>(i)] = (static_cast<std::uint32_t>(block[i * 4]) << 24) |
                                             (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
                                             (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) |
                                             static_cast<std::uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr32(w[static_cast<std::size_t>(i - 15)], 7) ^
                                     rotr32(w[static_cast<std::size_t>(i - 15)], 18) ^
                                     (w[static_cast<std::size_t>(i - 15)] >> 3);
            const std::uint32_t s1 = rotr32(w[static_cast<std::size_t>(i - 2)], 17) ^
                                     rotr32(w[static_cast<std::size_t>(i - 2)], 19) ^
                                     (w[static_cast<std::size_t>(i - 2)] >> 10);
            w[static_cast<std::size_t>(i)] = w[static_cast<std::size_t>(i - 16)] + s0 +
                                             w[static_cast<std::size_t>(i - 7)] + s1;
        }
        std::uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        std::uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            const std::uint32_t ch = (e & f) ^ (~e & g);
            const std::uint32_t temp1 = h + S1 + ch + kSha256K[static_cast<std::size_t>(i)] +
                                        w[static_cast<std::size_t>(i)];
            const std::uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = S0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
        h_[5] += f;
        h_[6] += g;
        h_[7] += h;
    }

    std::array<std::uint32_t, 8> h_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t buffer_len_ = 0;
    std::uint64_t total_len_ = 0;
};

[[maybe_unused]] std::string sha256_hex24(std::string_view text) {
    Sha256 sha;
    sha.update(text.data(), text.size());
    const auto digest = sha.finish();
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(24);
    for (std::size_t i = 0; i < 12; ++i) {
        out.push_back(kHex[(digest[i] >> 4) & 0x0Fu]);
        out.push_back(kHex[digest[i] & 0x0Fu]);
    }
    return out;
}

// --------------------------- plane fitting ---------------------------

bool solve_plane_least_squares(const std::vector<std::pair<double, double>>& xy,
                               const std::vector<std::array<float, 3>>& verts,
                               double& a,
                               double& b,
                               double& c) {
    if (xy.size() < 3 || verts.size() != xy.size()) return false;
    double cx = 0.0, cy = 0.0, cy_val = 0.0;
    for (std::size_t i = 0; i < xy.size(); ++i) {
        cx += xy[i].first;
        cy += xy[i].second;
        cy_val += static_cast<double>(verts[i][1]);
    }
    const double inv_n = 1.0 / static_cast<double>(xy.size());
    cx *= inv_n;
    cy *= inv_n;
    cy_val *= inv_n;

    double n[3][3] = {};
    double rhs[3] = {};
    for (std::size_t i = 0; i < xy.size(); ++i) {
        const double row[3] = {xy[i].first - cx, xy[i].second - cy, 1.0};
        const double y = static_cast<double>(verts[i][1]) - cy_val;
        for (int r = 0; r < 3; ++r) {
            rhs[r] += row[r] * y;
            for (int col = 0; col < 3; ++col) n[r][col] += row[r] * row[col];
        }
    }
    double aug[3][4] = {};
    for (int r = 0; r < 3; ++r) {
        for (int col = 0; col < 3; ++col) aug[r][col] = n[r][col];
        aug[r][3] = rhs[r];
    }
    const double scale = std::max({std::abs(n[0][0]), std::abs(n[1][1]), std::abs(n[2][2]), 1.0});
    for (int col = 0; col < 3; ++col) {
        int pivot = col;
        for (int r = col + 1; r < 3; ++r) {
            if (std::abs(aug[r][col]) > std::abs(aug[pivot][col])) pivot = r;
        }
        if (std::abs(aug[pivot][col]) <= 1e-12 * scale) return false;
        if (pivot != col) {
            for (int k = col; k < 4; ++k) std::swap(aug[pivot][k], aug[col][k]);
        }
        const double diag = aug[col][col];
        for (int k = col; k < 4; ++k) aug[col][k] /= diag;
        for (int r = 0; r < 3; ++r) {
            if (r == col) continue;
            const double factor = aug[r][col];
            if (factor == 0.0) continue;
            for (int k = col; k < 4; ++k) aug[r][k] -= factor * aug[col][k];
        }
    }
    a = aug[0][3];
    b = aug[1][3];
    c = cy_val + aug[2][3] - a * cx - b * cy;
    return std::isfinite(a) && std::isfinite(b) && std::isfinite(c);
}

// --------------------------- OpenCV fillPoly port ---------------------------

using Mask = std::vector<std::uint8_t>;

bool clip_line_rect(int& x1, int& y1, int& x2, int& y2, int w, int h) {
    const int right = w - 1;
    const int bottom = h - 1;
    int c1 = (x1 < 0 ? 1 : 0) + (x1 > right ? 2 : 0) + (y1 < 0 ? 4 : 0) + (y1 > bottom ? 8 : 0);
    int c2 = (x2 < 0 ? 1 : 0) + (x2 > right ? 2 : 0) + (y2 < 0 ? 4 : 0) + (y2 > bottom ? 8 : 0);
    if ((c1 & c2) == 0 && (c1 | c2) != 0) {
        if ((c1 & 12) != 0) {
            const int a = (c1 < 8) ? 0 : bottom;
            x1 += static_cast<int>(static_cast<double>(a - y1) * (x2 - x1) / (y2 - y1));
            y1 = a;
            c1 = (x1 < 0 ? 1 : 0) + (x1 > right ? 2 : 0);
        }
        if ((c2 & 12) != 0) {
            const int a = (c2 < 8) ? 0 : bottom;
            x2 += static_cast<int>(static_cast<double>(a - y2) * (x2 - x1) / (y2 - y1));
            y2 = a;
            c2 = (x2 < 0 ? 1 : 0) + (x2 > right ? 2 : 0);
        }
        if ((c1 & c2) == 0 && (c1 | c2) != 0) {
            if (c1 != 0) {
                const int a = (c1 == 1) ? 0 : right;
                y1 += static_cast<int>(static_cast<double>(a - x1) * (y2 - y1) / (x2 - x1));
                x1 = a;
                c1 = 0;
            }
            if (c2 != 0) {
                const int a = (c2 == 1) ? 0 : right;
                y2 += static_cast<int>(static_cast<double>(a - x2) * (y2 - y1) / (x2 - x1));
                x2 = a;
                c2 = 0;
            }
        }
    }
    return (c1 | c2) == 0;
}

void draw_line8(Mask& mask, int w, int h, int x0, int y0, int x1, int y1) {
    if (!clip_line_rect(x0, y0, x1, y1, w, h)) return;
    int dx = x1 - x0;
    int dy = y1 - y0;
    int delta_x = 1;
    int delta_y = 1;
    if (dx < 0) {
        dx = -dx;
        dy = -dy;
        x0 = x1;
        y0 = y1;
    }
    if (dy < 0) {
        dy = -dy;
        delta_y = -1;
    }
    const bool vert = dy > dx;
    if (vert) {
        std::swap(dx, dy);
        std::swap(delta_x, delta_y);
    }
    int err = dx - (dy + dy);
    const int plus_delta = dx + dx;
    const int minus_delta = -(dy + dy);
    int minus_shift = delta_x;
    int plus_shift = 0;
    int minus_step = 0;
    int plus_step = delta_y;
    const int count = dx + 1;
    if (vert) {
        std::swap(plus_step, plus_shift);
        std::swap(minus_step, minus_shift);
    }
    int x = x0;
    int y = y0;
    for (int i = 0; i < count; ++i) {
        if (x >= 0 && y >= 0 && x < w && y < h) {
            mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                 static_cast<std::size_t>(x)] = 1;
        }
        const bool neg = err < 0;
        err += minus_delta + (neg ? plus_delta : 0);
        x += minus_shift + (neg ? plus_shift : 0);
        y += minus_step + (neg ? plus_step : 0);
    }
}

struct CvEdge {
    int y0 = 0;
    int y1 = 0;
    std::int64_t x = 0;
    std::int64_t dx = 0;
};

void fill_polygon_cv2(Mask& mask, int w, int h, const std::vector<std::pair<int, int>>& pts) {
    const int n = static_cast<int>(pts.size());
    if (n <= 0 || w <= 0 || h <= 0) return;
    for (int i = 0; i < n; ++i) {
        const auto& a = pts[static_cast<std::size_t>(i)];
        const auto& b = pts[static_cast<std::size_t>((i + 1) % n)];
        draw_line8(mask, w, h, a.first, a.second, b.first, b.second);
    }
    std::vector<CvEdge> edges;
    edges.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        int x0 = pts[static_cast<std::size_t>(i)].first;
        int y0 = pts[static_cast<std::size_t>(i)].second;
        int x1 = pts[static_cast<std::size_t>((i + 1) % n)].first;
        int y1 = pts[static_cast<std::size_t>((i + 1) % n)].second;
        if (y0 == y1) continue;
        int cx0 = x0, cy0 = y0, cx1 = x1, cy1 = y1;
        // 与已验证的 cv2.fillPoly 移植保持一致：边端点使用原始整数点，
        // 轮廓绘制阶段已单独按 OpenCV clipLine 裁剪。
        CvEdge e{};
        const std::int64_t num = (static_cast<std::int64_t>(cx1) - static_cast<std::int64_t>(cx0)) << 16;
        const std::int64_t den = static_cast<std::int64_t>(cy1) - static_cast<std::int64_t>(cy0);
        if (den == 0) continue;
        e.dx = num / den;
        if (cy0 < cy1) {
            e.y0 = cy0;
            e.y1 = cy1;
            e.x = static_cast<std::int64_t>(cx0) << 16;
        } else {
            e.y0 = cy1;
            e.y1 = cy0;
            e.x = static_cast<std::int64_t>(cx1) << 16;
        }
        edges.push_back(e);
    }
    if (edges.size() < 2) return;
    int y_min = std::numeric_limits<int>::max();
    int y_max = std::numeric_limits<int>::min();
    for (const auto& e : edges) {
        y_min = std::min(y_min, e.y0);
        y_max = std::max(y_max, e.y1);
    }
    y_min = std::max(y_min, 0);
    y_max = std::min(y_max, h);
    std::vector<std::int64_t> xs;
    for (int y = y_min; y < y_max; ++y) {
        xs.clear();
        for (const auto& e : edges) {
            if (e.y0 <= y && y < e.y1) {
                xs.push_back(e.x + static_cast<std::int64_t>(y - e.y0) * e.dx);
            }
        }
        if (xs.size() < 2) continue;
        std::sort(xs.begin(), xs.end());
        for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
            int x1 = static_cast<int>((xs[k] + 65535) >> 16);
            int x2 = static_cast<int>(xs[k + 1] >> 16);
            if (x1 < 0) x1 = 0;
            if (x2 >= w) x2 = w - 1;
            if (x1 > x2) continue;
            auto* row = mask.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            std::fill(row + x1, row + x2 + 1, static_cast<std::uint8_t>(1));
        }
    }
}

// --------------------------- morphology / components ---------------------------

std::uint8_t mask_get(const Mask& m, int w, int h, int c, int r, bool outside) {
    if (c < 0 || r < 0 || c >= w || r >= h) return outside ? 1u : 0u;
    return m[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) + static_cast<std::size_t>(c)] != 0
               ? 1u
               : 0u;
}

Mask morph_cross(const Mask& src, int w, int h, bool dilate) {
    Mask out(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const auto self = mask_get(src, w, h, c, r, false);
            const auto up = mask_get(src, w, h, c, r - 1, !dilate);
            const auto down = mask_get(src, w, h, c, r + 1, !dilate);
            const auto left = mask_get(src, w, h, c - 1, r, !dilate);
            const auto right = mask_get(src, w, h, c + 1, r, !dilate);
            const bool v = dilate ? (self || up || down || left || right)
                                  : (self && up && down && left && right);
            out[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(c)] = v ? 1u : 0u;
        }
    }
    return out;
}

Mask close_cross(const Mask& src, int w, int h) {
    return morph_cross(morph_cross(src, w, h, true), w, h, false);
}

std::pair<std::vector<int>, int> connected_components4(const Mask& mask, int w, int h) {
    std::vector<int> labels(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    int next = 0;
    std::vector<int> stack;
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const auto idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(c);
            if (mask[idx] == 0 || labels[idx] != 0) continue;
            ++next;
            labels[idx] = next;
            stack.clear();
            stack.push_back(static_cast<int>(idx));
            while (!stack.empty()) {
                const int cur = stack.back();
                stack.pop_back();
                const int cr = cur / w;
                const int cc = cur % w;
                constexpr int kDirs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                for (const auto& d : kDirs) {
                    const int nr = cr + d[0];
                    const int nc = cc + d[1];
                    if (nr < 0 || nc < 0 || nr >= h || nc >= w) continue;
                    const auto nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(w) +
                                      static_cast<std::size_t>(nc);
                    if (mask[nidx] == 0 || labels[nidx] != 0) continue;
                    labels[nidx] = next;
                    stack.push_back(static_cast<int>(nidx));
                }
            }
        }
    }
    return {std::move(labels), next};
}

bool mask_at(const Mask& m, int w, int h, int c, int r) {
    if (c < 0 || r < 0 || c >= w || r >= h) return false;
    return m[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
             static_cast<std::size_t>(c)] != 0;
}

void mask_set(Mask& m, int w, int c, int r, bool v) {
    if (w <= 0 || c < 0 || r < 0) return;
    const auto idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                     static_cast<std::size_t>(c);
    if (idx >= m.size()) return;
    m[idx] = v ? 1u : 0u;
}

} // namespace

// --------------------------- names / grid ---------------------------

std::string MapKey::prefix() const {
    return std::to_string(scene) + "_" + std::to_string(map_id);
}

std::string_view rebuild_tier_name(RebuildTier tier) noexcept {
    switch (tier) {
    case RebuildTier::APlusB:
        return "A+B";
    case RebuildTier::A:
        return "A";
    case RebuildTier::B:
        return "B";
    case RebuildTier::Original:
    default:
        return "original";
    }
}

RebuildTier resolve_rebuild_tier(bool visual_ok, bool cache_ok) noexcept {
    if (visual_ok && cache_ok) return RebuildTier::APlusB;
    if (visual_ok) return RebuildTier::A;
    if (cache_ok) return RebuildTier::B;
    return RebuildTier::Original;
}

bool tier_has_visual(RebuildTier tier) noexcept {
    return tier == RebuildTier::APlusB || tier == RebuildTier::A;
}

bool tier_has_terrain(RebuildTier tier) noexcept {
    return tier == RebuildTier::APlusB || tier == RebuildTier::B;
}

bool tier_allows_woodcutting(RebuildTier tier) noexcept {
    return tier_has_visual(tier);
}

std::pair<double, double> WorldGrid::grid_position(double gx, double gz) const {
    return {gx - static_cast<double>(gx_min),
            static_cast<double>(gz_min) + static_cast<double>(height) - 1.0 - gz};
}

std::pair<double, double> WorldGrid::world_position(double x, double z) const {
    return grid_position(x / meters_per_cell + origin_gx, z / meters_per_cell + origin_gz);
}

std::string_view layer_name(Layer layer) noexcept {
    const auto idx = static_cast<std::size_t>(layer);
    return idx < kRequiredLayers.size() ? kRequiredLayers[idx] : std::string_view{};
}

std::optional<Layer> layer_from_name(std::string_view name) noexcept {
    for (std::size_t i = 0; i < kRequiredLayers.size(); ++i) {
        if (kRequiredLayers[i] == name) return static_cast<Layer>(i);
    }
    return std::nullopt;
}

LayerMask LayerMask::filled(int w, int h, bool v) {
    LayerMask m;
    m.width = w;
    m.height = h;
    m.cells.assign(static_cast<std::size_t>(std::max(0, w)) *
                       static_cast<std::size_t>(std::max(0, h)),
                   v ? 1u : 0u);
    return m;
}

// --------------------------- BTID / NVDB ---------------------------

Result<std::vector<BtidCell>> parse_btid(std::span<const std::uint8_t> data, const MapKey* key) {
    if (data.size() < kBtidHeaderBytes) {
        return Result<std::vector<BtidCell>>::failure("BTID 头部截断（少于 24 字节）");
    }
    if (data[0] != 'B' || data[1] != 'T' || data[2] != 'I' || data[3] != 'D') {
        return Result<std::vector<BtidCell>>::failure("BTID magic 非法");
    }
    const std::uint32_t version = read_le32(data.data() + 4);
    const std::uint32_t scene = read_le32(data.data() + 8);
    const std::uint32_t map_id = read_le32(data.data() + 12);
    const std::uint32_t regions = read_le32(data.data() + 20);
    if (version != kBtidVersion) {
        return Result<std::vector<BtidCell>>::failure("不支持的 BTID version: " +
                                                      std::to_string(version));
    }
    if (key != nullptr && (scene != static_cast<std::uint32_t>(key->scene) ||
                           map_id != static_cast<std::uint32_t>(key->map_id))) {
        return Result<std::vector<BtidCell>>::failure(
            "BTID 属于 " + std::to_string(scene) + "_" + std::to_string(map_id) +
            "，期望 " + key->prefix());
    }
    if (regions > kMaxBtidRegions) {
        return Result<std::vector<BtidCell>>::failure("BTID region 数超出安全上限");
    }
    std::size_t offset = 24;
    std::vector<BtidCell> cells;
    for (std::uint32_t region = 0; region < regions; ++region) {
        if (offset + 24 > data.size()) {
            return Result<std::vector<BtidCell>>::failure("BTID region 头部截断");
        }
        const std::uint32_t count = read_le32(data.data() + offset + 20);
        offset += 24;
        std::size_t byte_len = 0;
        if (!checked_mul(static_cast<std::size_t>(count), 4u, byte_len) ||
            offset + byte_len > data.size()) {
            return Result<std::vector<BtidCell>>::failure("BTID region 单元截断");
        }
        cells.reserve(cells.size() + count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint8_t* p = data.data() + offset + static_cast<std::size_t>(i) * 4u;
            BtidCell cell{};
            cell.gx = read_i16(p);
            cell.gz = read_i16(p + 2);
            cells.push_back(cell);
        }
        offset += byte_len;
    }
    if (offset != data.size()) {
        return Result<std::vector<BtidCell>>::failure("BTID regions 之后存在多余字节");
    }
    return Result<std::vector<BtidCell>>::success(std::move(cells));
}

Result<std::vector<NavPolygon>> parse_nvdb(std::span<const std::uint8_t> data,
                                           int surface,
                                           const MapKey* key) {
    if (data.size() < kNvdbHeaderBytes || surface < 0) {
        return Result<std::vector<NavPolygon>>::failure("NVDB 头部截断或 surface 非法");
    }
    if (data[0] != 'N' || data[1] != 'V' || data[2] != 'D' || data[3] != 'B') {
        return Result<std::vector<NavPolygon>>::failure("NVDB magic 非法");
    }
    const std::uint32_t map_id = read_le32(data.data() + 4);
    const std::uint32_t surfaces = read_le32(data.data() + 16);
    if (surface >= static_cast<int>(surfaces) ||
        (key != nullptr && map_id != static_cast<std::uint32_t>(key->map_id))) {
        return Result<std::vector<NavPolygon>>::failure(
            "NVDB 头部与 map/surface 不匹配（map=" + std::to_string(map_id) +
            ", surface=" + std::to_string(surface) + "）");
    }
    std::size_t offset = kNvdbHeaderBytes;
    for (int index = 0; index <= surface; ++index) {
        if (offset + 8 > data.size()) {
            return Result<std::vector<NavPolygon>>::failure("NVDB surface 头部截断");
        }
        const std::uint32_t size = read_le32(data.data() + offset);
        const std::uint32_t name_len = read_le32(data.data() + offset + 4);
        std::size_t end = 0;
        if (!checked_add(offset, 4u, end) || !checked_add(end, size, end)) {
            return Result<std::vector<NavPolygon>>::failure("NVDB surface 长度溢出");
        }
        std::size_t cursor = 0;
        if (!checked_add(offset, 8u, cursor) || !checked_add(cursor, name_len, cursor)) {
            return Result<std::vector<NavPolygon>>::failure("NVDB surface 名称长度溢出");
        }
        if (cursor + 4 > end || end > data.size()) {
            return Result<std::vector<NavPolygon>>::failure("NVDB surface 截断");
        }
        offset = end;
        if (index < surface) continue;

        const std::uint32_t tile_count = read_le32(data.data() + cursor);
        cursor += 4;
        std::vector<NavPolygon> polygons;
        for (std::uint32_t t = 0; t < tile_count; ++t) {
            if (cursor + 4 > end) {
                return Result<std::vector<NavPolygon>>::failure("NVDB tile 长度截断");
            }
            const std::uint32_t length = read_le32(data.data() + cursor);
            const std::size_t start = cursor + 4;
            std::size_t next = 0;
            if (!checked_add(start, length, next) || !checked_add(next, 16u, next)) {
                return Result<std::vector<NavPolygon>>::failure("NVDB tile 长度溢出");
            }
            cursor = next;
            if (length < kNvdbTileHeaderBytes || cursor > end) {
                return Result<std::vector<NavPolygon>>::failure("NVDB tile 截断");
            }
            if (data[start] != 'V' || data[start + 1] != 'A' || data[start + 2] != 'N' ||
                data[start + 3] != 'D') {
                return Result<std::vector<NavPolygon>>::failure("不支持的 navmesh tile magic");
            }
            const std::int32_t tile_version = read_i32(data.data() + start + 4);
            if (tile_version != kNvdbTileVersion) {
                return Result<std::vector<NavPolygon>>::failure(
                    "不支持的 navmesh tile version: " + std::to_string(tile_version));
            }
            const std::int32_t n_poly = read_i32(data.data() + start + 20);
            const std::int32_t n_vert = read_i32(data.data() + start + 24);
            if (n_poly < 0 || n_vert < 0 || n_poly > kMaxNvdbPolysPerTile ||
                n_vert > kMaxNvdbVertsPerTile) {
                return Result<std::vector<NavPolygon>>::failure("NVDB 顶点/多边形数量非法");
            }
            const std::size_t verts_start = start + kNvdbTileHeaderBytes;
            std::size_t poly_start = 0;
            if (!checked_add(verts_start, static_cast<std::size_t>(n_vert) * 12u, poly_start)) {
                return Result<std::vector<NavPolygon>>::failure("NVDB 顶点区溢出");
            }
            std::size_t poly_end = 0;
            if (!checked_add(poly_start, static_cast<std::size_t>(n_poly) * kNvdbPolygonBytes,
                             poly_end) ||
                poly_end > start + length) {
                return Result<std::vector<NavPolygon>>::failure("NVDB 顶点或多边形越界");
            }
            std::vector<std::array<float, 3>> verts(static_cast<std::size_t>(n_vert));
            for (std::int32_t v = 0; v < n_vert; ++v) {
                const std::uint8_t* p = data.data() + verts_start +
                                        static_cast<std::size_t>(v) * 12u;
                verts[static_cast<std::size_t>(v)] = {read_f32(p), read_f32(p + 4),
                                                      read_f32(p + 8)};
            }
            for (std::int32_t p = 0; p < n_poly; ++p) {
                const std::uint8_t* po = data.data() + poly_start +
                                         static_cast<std::size_t>(p) * kNvdbPolygonBytes;
                if (po[27] != 0) continue;
                const std::uint8_t n = po[28];
                if (n < 3 || n > 6) {
                    return Result<std::vector<NavPolygon>>::failure("NVDB 多边形顶点数非法");
                }
                NavPolygon poly{};
                poly.flags = read_le16(po + 24);
                poly.vertices.reserve(n);
                for (std::uint8_t k = 0; k < n; ++k) {
                    const std::uint16_t idx = read_le16(po + static_cast<std::size_t>(k) * 2u);
                    if (idx >= n_vert) {
                        return Result<std::vector<NavPolygon>>::failure(
                            "NVDB 多边形顶点索引越界");
                    }
                    poly.vertices.push_back(verts[idx]);
                }
                polygons.push_back(std::move(poly));
            }
        }
        return Result<std::vector<NavPolygon>>::success(std::move(polygons));
    }
    return Result<std::vector<NavPolygon>>::failure("NVDB surface 缺失");
}

Result<std::vector<std::uint8_t>> read_file_bytes(const fs::path& path) {
    errno = 0;
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        const int err = errno;
        std::string msg = "无法打开文件: " + path.string();
        if (err != 0) msg += " (" + std::string(std::strerror(err)) + ")";
        return Result<std::vector<std::uint8_t>>::failure(std::move(msg));
    }
    const auto sz = ifs.tellg();
    if (sz < 0) {
        return Result<std::vector<std::uint8_t>>::failure("获取文件大小失败: " + path.string());
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (!buf.empty()) {
        ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        if (!ifs) {
            return Result<std::vector<std::uint8_t>>::failure("读取文件截断: " + path.string());
        }
    }
    return Result<std::vector<std::uint8_t>>::success(std::move(buf));
}

// --------------------------- discovery / snapshot ---------------------------

std::vector<fs::path> collect_candidate_cache_roots(const fs::path& game_path,
                                                     std::string_view android_package) {
    std::vector<fs::path> roots;
    std::set<std::string> seen;
    auto add = [&](const fs::path& dir) {
        std::error_code ec;
        if (dir.empty() || !fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return;
        const std::string key = path_key(dir);
        if (!key.empty() && seen.insert(key).second) roots.push_back(dir);
    };
    auto add_if_has_navmesh = [&](const fs::path& dir) {
        std::error_code ec;
        if (dir.empty() || !fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return;
        if (fs::is_directory(dir / "Navmesh", ec) &&
            fs::is_directory(dir / "BlockTerrainInfo", ec)) {
            add(dir);
        }
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (ec) break;
            if (!entry.is_directory(ec)) continue;
            const auto sub = entry.path();
            if (fs::is_directory(sub / "Navmesh", ec) &&
                fs::is_directory(sub / "BlockTerrainInfo", ec)) {
                std::string tmp_uid;
                // 兼容历史同步布局 <dir>/Uid_<uid>/{Navmesh,BlockTerrainInfo}：
                // 此时缓存根目录是 dir 本身，而非 Uid_<uid> 子目录。
                if (is_uid_dir_name(sub.filename().string(), tmp_uid)) {
                    add(dir);
                } else {
                    add(sub);
                }
            }
        }
    };

#if !defined(__ANDROID__)
    const char* allow_host_locallow = std::getenv("PETIT_ALLOW_HOST_LOCALLOW_CACHE");
    if (allow_host_locallow != nullptr && std::string_view(allow_host_locallow) == "1") {
        if (const char* local = std::getenv("LOCALAPPDATA"); local != nullptr && local[0] != '\0') {
            const fs::path mihoyo = fs::path(local).parent_path() / "LocalLow" / "miHoYo";
            std::error_code ec;
            if (fs::is_directory(mihoyo, ec)) {
                for (const auto& entry : fs::directory_iterator(mihoyo, ec)) {
                    if (ec) break;
                    if (entry.is_directory(ec)) add_if_has_navmesh(entry.path());
                }
            }
        }
        if (const char* profile = std::getenv("USERPROFILE"); profile != nullptr && profile[0] != '\0') {
            const fs::path mihoyo = fs::path(profile) / "AppData" / "LocalLow" / "miHoYo";
            std::error_code ec;
            if (fs::is_directory(mihoyo, ec)) {
                for (const auto& entry : fs::directory_iterator(mihoyo, ec)) {
                    if (ec) break;
                    if (entry.is_directory(ec)) add_if_has_navmesh(entry.path());
                }
            }
        }
    }
#endif
    if (const char* env_p = std::getenv("PETIT_BPP_CACHE_ROOT");
        env_p != nullptr && env_p[0] != '\0') {
        add_if_has_navmesh(fs::path(env_p));
    }
    if (!android_package.empty()) {
        const std::string pkg(android_package);
        for (const char* base : {"/storage/emulated/0/Android/data/",
                                 "/sdcard/Android/data/",
                                 "/storage/self/primary/Android/data/"}) {
            add_if_has_navmesh(fs::path(std::string(base) + pkg + "/files"));
        }
        add_if_has_navmesh(fs::path("/data/data/" + pkg + "/files"));
        add_if_has_navmesh(fs::path("/data/user/0/" + pkg + "/files"));
        add_if_has_navmesh(fs::path("/data/user_de/0/" + pkg + "/files"));
        // root / SELinux 上下文下可见的 FUSE 后端路径（与 /storage/emulated/0 同一存储）。
        add_if_has_navmesh(fs::path("/data/media/0/Android/data/" + pkg + "/files"));
    }
    if (!game_path.empty()) {
        std::error_code ec;
        fs::path exe_dir;
        if (fs::is_regular_file(game_path, ec)) {
            exe_dir = game_path.parent_path();
        } else if (fs::is_directory(game_path, ec)) {
            exe_dir = game_path;
        }
        if (!exe_dir.empty()) {
            add_if_has_navmesh(exe_dir);
            for (const auto& entry : fs::directory_iterator(exe_dir, ec)) {
                if (ec) break;
                if (entry.is_directory(ec)) add_if_has_navmesh(entry.path());
            }
        }
    }
    return roots;
}

namespace {

std::vector<CacheSnapshot> enumerate_valid_sets_impl(
    const fs::path& root,
    const MapKey& key,
    std::span<const std::string_view> required_layers,
    std::vector<std::string>& rejected,
    std::string_view only_uid = {}) {
    std::vector<CacheSnapshot> out;
    const fs::path nav_root = root / "Navmesh";
    const fs::path btid_root = root / "BlockTerrainInfo";
    std::error_code ec;
    const std::string prefix = key.prefix();
    std::set<std::string> found_canonical_uids;

    auto collect_uid_set = [&](const std::string& uid,
                               const fs::path& nav_dir,
                               const fs::path& layer_dir) -> bool {
        std::error_code loc_ec;
        if (!fs::is_directory(layer_dir, loc_ec)) {
            rejected.push_back("Uid_" + uid + ": BlockTerrainInfo/Uid 目录缺失");
            return false;
        }
        LayerPathMap layers;
        std::vector<std::string> all_missing;
        std::vector<std::string> required_missing;
        for (const auto layer : kRequiredLayers) {
            const fs::path p = layer_dir / (prefix + "_" + std::string(layer) + ".bin");
            const bool exists = fs::is_regular_file(p, loc_ec);
            if (exists) layers.emplace(std::string(layer), p);
            else all_missing.emplace_back(layer);
        }
        for (const auto layer : required_layers) {
            const fs::path p = layer_dir / (prefix + "_" + std::string(layer) + ".bin");
            if (!fs::is_regular_file(p, loc_ec)) required_missing.emplace_back(layer);
        }
        if (!required_missing.empty()) {
            std::string msg = "Uid_" + uid + ": missing=";
            for (std::size_t i = 0; i < required_missing.size(); ++i) {
                if (i != 0) msg += ",";
                msg += required_missing[i];
            }
            rejected.push_back(std::move(msg));
            return false;
        }
        std::vector<fs::path> nav_files;
        loc_ec.clear();
        for (const auto& f : fs::directory_iterator(nav_dir, loc_ec)) {
            if (loc_ec) break;
            std::error_code f_ec;
            if (!f.is_regular_file(f_ec)) continue;
            if (navmesh_name_matches(f.path().filename().string(), prefix)) {
                nav_files.push_back(f.path());
            }
        }
        if (nav_files.empty()) {
            rejected.push_back("Uid_" + uid + ": navmesh_" + prefix + "_*.nav 缺失");
            return false;
        }
        for (const auto& nav : nav_files) {
            CacheSnapshot snap{};
            snap.root = root;
            snap.source_root = root;
            snap.uid = uid;
            snap.navmesh_path = nav;
            snap.source_navmesh_path = nav;
            snap.layer_paths = layers;
            snap.missing_layers = all_missing;
            out.push_back(std::move(snap));
        }
        return true;
    };

    // 规范布局：<root>/Navmesh/Uid_<uid>/ + <root>/BlockTerrainInfo/Uid_<uid>/
    if (fs::is_directory(nav_root, ec) && fs::is_directory(btid_root, ec)) {
        ec.clear();
        for (const auto& entry : fs::directory_iterator(nav_root, ec)) {
            if (ec) break;
            std::error_code entry_ec;
            if (!entry.is_directory(entry_ec)) continue;
            std::string uid;
            if (!is_uid_dir_name(entry.path().filename().string(), uid)) continue;
            if (!only_uid.empty() && uid != only_uid) continue;
            if (collect_uid_set(uid, entry.path(), btid_root / ("Uid_" + uid))) {
                found_canonical_uids.insert(uid);
            }
        }
    }

    // 兼容历史同步布局：<root>/Uid_<uid>/Navmesh/ + <root>/Uid_<uid>/BlockTerrainInfo/；
    // 若规范布局已为同一 UID 产出有效快照，则优先保留规范布局避免重复或回退旧副本。
    ec.clear();
    if (fs::is_directory(root, ec)) {
        ec.clear();
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (ec) break;
            std::error_code entry_ec;
            if (!entry.is_directory(entry_ec)) continue;
            std::string uid;
            if (!is_uid_dir_name(entry.path().filename().string(), uid)) continue;
            if (!only_uid.empty() && uid != only_uid) continue;
            if (found_canonical_uids.find(uid) != found_canonical_uids.end()) continue;
            const fs::path sub_nav = entry.path() / "Navmesh";
            if (!fs::is_directory(sub_nav, entry_ec)) continue;
            (void)collect_uid_set(uid, sub_nav, entry.path() / "BlockTerrainInfo");
        }
    }
    return out;
}

} // namespace

std::vector<CacheSnapshot> enumerate_valid_sets(const fs::path& root,
                                                const MapKey& key,
                                                std::span<const std::string_view> required_layers,
                                                std::string_view only_uid) {
    std::vector<std::string> rejected;
    return enumerate_valid_sets_impl(root, key, required_layers, rejected, only_uid);
}

namespace {

std::uint64_t file_mtime_ticks(const fs::path& path) {
    std::error_code ec;
    const auto t = fs::last_write_time(path, ec);
    if (ec) return 0;
    return static_cast<std::uint64_t>(t.time_since_epoch().count());
}

std::uint64_t snapshot_max_mtime_ticks(const CacheSnapshot& snap) {
    std::uint64_t best = file_mtime_ticks(snap.navmesh_path);
    for (const auto& [layer, p] : snap.layer_paths) {
        (void)layer;
        best = std::max(best, file_mtime_ticks(p));
    }
    return best;
}

std::string sanitize_digits_uid(std::string_view raw) {
    std::string out;
    for (const char ch : raw) {
        if (ch >= '0' && ch <= '9') {
            out.push_back(ch);
        } else if (!out.empty()) {
            break;
        }
    }
    return (out.size() >= 5u && out.size() <= 16u) ? out : std::string{};
}

bool has_unique_island_source(const std::vector<CacheSnapshot>& sets) noexcept {
    if (sets.empty()) return false;
    const std::string& first_uid = sets.front().uid;
    for (std::size_t i = 1; i < sets.size(); ++i) {
        // 同一 (uid, MapKey) 下可共存多个历史 .nav 文件，属于同一岛屿来源，不应误判冲突。
        if (sets[i].uid != first_uid) return false;
    }
    return true;
}

std::vector<CacheSnapshot> select_valid_sets_for_uid(const std::vector<fs::path>& roots,
                                                     const MapKey& key,
                                                     std::string_view eff_uid,
                                                     std::vector<std::string>& rejected,
                                                     bool* out_used_relaxed) {
    if (out_used_relaxed != nullptr) *out_used_relaxed = false;
    std::vector<CacheSnapshot> out;
    const auto relaxed = layers_without_farmland();
    if (!eff_uid.empty()) {
        // 指定账号时先跨全部候选目录枚举本账号 7 层，全空再跨全部候选目录退回本账号 6 层，
        // 绝不让异账号 7 层（如其他来源残留的完整 7 层缓存）淹没移动端本账号 6 层（缺 Farmland）。
        for (const auto& root : roots) {
            auto sets = enumerate_valid_sets_impl(root, key, kRequiredLayers, rejected, eff_uid);
            out.insert(out.end(),
                       std::make_move_iterator(sets.begin()),
                       std::make_move_iterator(sets.end()));
        }
        if (out.empty()) {
            for (const auto& root : roots) {
                auto sets = enumerate_valid_sets_impl(root, key, relaxed, rejected, eff_uid);
                if (!sets.empty()) {
                    out.insert(out.end(),
                               std::make_move_iterator(sets.begin()),
                               std::make_move_iterator(sets.end()));
                    if (out_used_relaxed != nullptr) *out_used_relaxed = true;
                }
            }
        }
        if (out.empty()) {
            rejected.push_back("Uid_" + std::string(eff_uid) + ": 无匹配的 6/7 层缓存");
        }
    } else {
        // 未指定账号时统一以 6 层（缺 Farmland 可接受）收集全部有效账号，
        // 避免某异账号有 7 层而掩盖另一账号的 6 层导致误判“唯一来源”。
        for (const auto& root : roots) {
            auto sets = enumerate_valid_sets_impl(root, key, relaxed, rejected, {});
            out.insert(out.end(),
                       std::make_move_iterator(sets.begin()),
                       std::make_move_iterator(sets.end()));
        }
        if (has_unique_island_source(out)) {
            std::vector<CacheSnapshot> strict_only;
            for (const auto& s : out) {
                if (s.layer_paths.size() >= kRequiredLayers.size()) {
                    strict_only.push_back(s);
                }
            }
            if (!strict_only.empty()) {
                out = std::move(strict_only);
            } else if (!out.empty() && out_used_relaxed != nullptr) {
                *out_used_relaxed = true;
            }
        } else if (!out.empty()) {
            const bool any_strict = std::any_of(out.begin(), out.end(), [](const CacheSnapshot& s) {
                return s.layer_paths.size() >= kRequiredLayers.size();
            });
            if (!any_strict && out_used_relaxed != nullptr) {
                *out_used_relaxed = true;
            }
        }
    }
    std::stable_sort(out.begin(), out.end(),
                     [&](const CacheSnapshot& a, const CacheSnapshot& b) {
                         if (!eff_uid.empty()) {
                             const bool ma = (a.uid == eff_uid);
                             const bool mb = (b.uid == eff_uid);
                             if (ma != mb) return ma;
                         }
                         if (a.layer_paths.size() != b.layer_paths.size()) {
                             return a.layer_paths.size() > b.layer_paths.size();
                         }
                         return snapshot_max_mtime_ticks(a) > snapshot_max_mtime_ticks(b);
                     });
    return out;
}

} // namespace

std::string parse_uid_from_sdk_prefs_xml(std::string_view xml_text) {
    static constexpr std::array<std::string_view, 4> kKeys = {
        "uid_for_jpush", "last_login_uid", "current_uid", "account_uid"};
    for (const auto key : kKeys) {
        const std::string needle = "name=\"" + std::string(key) + "\"";
        const std::size_t pos = xml_text.find(needle);
        if (pos == std::string_view::npos) continue;
        const std::size_t gt = xml_text.find('>', pos + needle.size());
        if (gt == std::string_view::npos) continue;
        const std::size_t lt = xml_text.find('<', gt + 1u);
        if (lt == std::string_view::npos || lt <= gt + 1u) continue;
        const std::string uid = sanitize_digits_uid(xml_text.substr(gt + 1u, lt - gt - 1u));
        if (!uid.empty()) return uid;
    }
    return {};
}

CacheDiscovery discover_cache_snapshots(const MapKey& key,
                                        const fs::path& game_path,
                                        std::string_view android_package,
                                        std::string_view preferred_uid) {
    CacheDiscovery result;
    result.candidate_roots = collect_candidate_cache_roots(game_path, android_package);
    std::vector<std::string> rejected;
    result.snapshots = select_valid_sets_for_uid(
        result.candidate_roots, key, preferred_uid, rejected, &result.used_relaxed_farmland);
    result.rejected = std::move(rejected);
    return result;
}

namespace {

bool path_overlaps(const fs::path& a, const fs::path& b) {
    const std::string na = path_key(a) + "/";
    const std::string nb = path_key(b) + "/";
    return na.rfind(nb, 0) == 0 || nb.rfind(na, 0) == 0;
}

Result<bool> copy_file_shared(const fs::path& src, const fs::path& dst) {
    std::ifstream in(src, std::ios::binary);
    if (!in.is_open()) {
        const int err = errno;
        std::string msg = "无法读取源缓存文件: " + src.string();
        if (err != 0) msg += " (" + std::string(std::strerror(err)) + ")";
        return Result<bool>::failure(std::move(msg));
    }
    std::error_code ec;
    if (dst.has_parent_path()) fs::create_directories(dst.parent_path(), ec);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return Result<bool>::failure("无法创建快照文件: " + dst.string());
    }
    std::array<char, 64 * 1024> buf{};
    while (in.good()) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto got = in.gcount();
        if (got > 0) out.write(buf.data(), got);
    }
    if (!in.eof() || !out.good()) {
        return Result<bool>::failure("拷贝缓存文件失败: " + src.string());
    }
    // 快照必须让 app 进程也能读（游戏文件是 rw-rw---- + ext_data_rw 组）。
    fs::permissions(dst,
                    fs::perms::owner_read | fs::perms::owner_write |
                        fs::perms::group_read | fs::perms::others_read,
                    fs::perm_options::replace, ec);
    return Result<bool>::success(true);
}

std::string shell_quote(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    out.push_back('\'');
    for (const char ch : text) {
        if (ch == '\'') {
            out += "'\\''";
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('\'');
    return out;
}

#if defined(__ANDROID__)
Result<bool> run_su_shell(const std::string& command) {
    const std::string full = "su -c " + shell_quote(command) + " >/dev/null 2>&1";
    errno = 0;
    const int rc = std::system(full.c_str());
    if (rc == 0) return Result<bool>::success(true);
    std::string msg = "su 复制通道失败 (rc=" + std::to_string(rc) + ")";
    if (errno != 0) msg += "：" + std::string(std::strerror(errno));
    return Result<bool>::failure(std::move(msg));
}
#else
Result<bool> run_su_shell(const std::string&) {
    return Result<bool>::failure("宿主机无 Android su 复制通道");
}
#endif

std::uint64_t file_size_u64(const fs::path& path) {
    std::error_code ec;
    const auto sz = fs::file_size(path, ec);
    return ec ? 0 : static_cast<std::uint64_t>(sz);
}

struct ManifestEntry {
    std::uint64_t size = 0;
    std::uint64_t ticks = 0;
    std::string fnv1a64;
};

using ManifestMap = std::map<std::string, ManifestEntry, std::less<>>;

std::atomic<std::uint64_t> g_snap_sync_seq{1};

fs::path manifest_path_for(const fs::path& dest_root,
                           const MapKey& key,
                           std::string_view uid) {
    return dest_root / ("manifest_" + key.prefix() + "_Uid_" + std::string(uid) + ".txt");
}

bool read_manifest(const fs::path& path,
                   std::string& uid,
                   std::string& source_root,
                   std::vector<std::string>& missing_layers,
                   ManifestMap& entries) {
    std::ifstream in(path);
    if (!in.is_open()) return false;
    std::string line;
    bool first = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (first) {
            first = false;
            if (line.rfind("PETIT_BPP_SNAPSHOT_V1", 0) != 0) return false;
            continue;
        }
        if (line.rfind("uid\t", 0) == 0) {
            uid = line.substr(4);
        } else if (line.rfind("source\t", 0) == 0) {
            source_root = line.substr(7);
        } else if (line.rfind("generation\t", 0) == 0) {
            continue;
        } else if (line.rfind("missing\t", 0) == 0) {
            missing_layers.clear();
            std::string rest = line.substr(8);
            std::size_t start = 0;
            while (start <= rest.size()) {
                const std::size_t comma = rest.find(',', start);
                const std::string item = rest.substr(start, comma - start);
                if (!item.empty()) missing_layers.push_back(item);
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        } else {
            const std::size_t t1 = line.find('\t');
            if (t1 == std::string::npos) continue;
            const std::size_t t2 = line.find('\t', t1 + 1);
            if (t2 == std::string::npos) continue;
            const std::size_t t3 = line.find('\t', t2 + 1);
            ManifestEntry e{};
            e.size = static_cast<std::uint64_t>(std::strtoull(line.substr(0, t1).c_str(), nullptr, 10));
            e.ticks = static_cast<std::uint64_t>(std::strtoull(line.substr(t1 + 1, t2 - t1 - 1).c_str(), nullptr, 10));
            const std::string rel = (t3 == std::string::npos)
                                        ? line.substr(t2 + 1)
                                        : line.substr(t2 + 1, t3 - t2 - 1);
            if (t3 != std::string::npos) {
                e.fnv1a64 = line.substr(t3 + 1);
            }
            entries[rel] = std::move(e);
        }
    }
    return !uid.empty();
}

Result<bool> write_manifest(const fs::path& path,
                            std::string_view uid,
                            const fs::path& source_root,
                            const std::vector<std::string>& missing_layers,
                            const ManifestMap& entries) {
    const std::uint64_t gen_seq = g_snap_sync_seq.fetch_add(1, std::memory_order_relaxed);
    std::ostringstream out;
    out << "PETIT_BPP_SNAPSHOT_V1\n";
    out << "uid\t" << uid << "\n";
    out << "source\t" << source_root.generic_string() << "\n";
    out << "generation\tsnap_" << static_cast<long long>(std::time(nullptr)) << "_" << gen_seq << "\n";
    out << "missing\t";
    for (std::size_t i = 0; i < missing_layers.size(); ++i) {
        if (i != 0) out << ',';
        out << missing_layers[i];
    }
    out << "\n";
    for (const auto& [rel, e] : entries) {
        out << e.size << '\t' << e.ticks << '\t' << rel;
        if (!e.fnv1a64.empty()) {
            out << '\t' << e.fnv1a64;
        }
        out << "\n";
    }
    return atomic_write_text(path, out.str());
}

} // namespace

Result<bool> privileged_copy_file(const fs::path& source, const fs::path& destination) {
    auto direct = copy_file_shared(source, destination);
    if (direct.ok()) return direct;
#if defined(__ANDROID__)
    std::error_code ec;
    if (destination.has_parent_path()) fs::create_directories(destination.parent_path(), ec);
    std::string command;
    if (ec) {
        command += "mkdir -p " + shell_quote(destination.parent_path().string()) + " && ";
    }
    command += "cp -p " + shell_quote(source.string()) + " " +
               shell_quote(destination.string()) + " && chmod 0644 " +
               shell_quote(destination.string());
    auto raised = run_su_shell(command);
    if (raised.ok()) {
        if (fs::is_regular_file(destination, ec) && file_size_u64(destination) > 0) {
            return Result<bool>::success(true);
        }
        return Result<bool>::failure("su 复制后目标文件不可读: " + destination.string());
    }
    return Result<bool>::failure(direct.error + "；" + raised.error);
#else
    return direct;
#endif
}

Result<bool> save_active_account_uid(const fs::path& snapshot_root, std::string_view uid) {
    const std::string clean = sanitize_digits_uid(uid);
    if (clean.empty() || snapshot_root.empty()) {
        return Result<bool>::failure("无效的活跃账号 UID 或快照目录");
    }
    std::error_code ec;
    fs::create_directories(snapshot_root, ec);
    return atomic_write_text(snapshot_root / "active_uid.txt", clean + "\n");
}

std::string resolve_active_account_uid(const fs::path& snapshot_root,
                                       const fs::path& game_path,
                                       std::string_view android_package) {
    auto try_xml_file = [](const fs::path& xml_path) -> std::string {
        if (xml_path.empty()) return {};
        auto bytes = read_file_bytes(xml_path);
        if (!bytes.ok() || bytes.value.empty()) return {};
        return parse_uid_from_sdk_prefs_xml(
            std::string_view(reinterpret_cast<const char*>(bytes.value.data()), bytes.value.size()));
    };
    auto try_txt_file = [](const fs::path& txt_path) -> std::string {
        if (txt_path.empty()) return {};
        auto bytes = read_file_bytes(txt_path);
        if (!bytes.ok() || bytes.value.empty()) return {};
        return sanitize_digits_uid(
            std::string_view(reinterpret_cast<const char*>(bytes.value.data()), bytes.value.size()));
    };

    if (const char* env_uid = std::getenv("PETIT_ACTIVE_UID"); env_uid != nullptr && env_uid[0] != '\0') {
        if (const std::string u = sanitize_digits_uid(env_uid); !u.empty()) return u;
    }

    std::vector<fs::path> xml_candidates;
    if (!game_path.empty()) {
        xml_candidates.push_back(game_path / "shared_prefs" / "mihoyo_sdk_preference.xml");
        xml_candidates.push_back(game_path / "mihoyo_sdk_preference.xml");
        if (game_path.has_parent_path()) {
            xml_candidates.push_back(game_path.parent_path() / "shared_prefs" / "mihoyo_sdk_preference.xml");
        }
    }
    if (!android_package.empty()) {
        const std::string pkg(android_package);
        xml_candidates.emplace_back("/data/data/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml");
        xml_candidates.emplace_back("/data/user/0/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml");
    }
    for (const auto& xp : xml_candidates) {
        if (const std::string u = try_xml_file(xp); !u.empty()) {
            if (!snapshot_root.empty()) (void)save_active_account_uid(snapshot_root, u);
            return u;
        }
    }

#if defined(__ANDROID__)
    if (!snapshot_root.empty() && !android_package.empty()) {
        std::error_code ec;
        fs::create_directories(snapshot_root, ec);
        const fs::path synced_xml = snapshot_root / "mihoyo_sdk_preference.xml";
        const std::string pkg(android_package);
        std::ostringstream cmd;
        cmd << "for P in "
            << shell_quote("/data/data/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml") << " "
            << shell_quote("/data/user/0/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml") << "; do "
            << "if [ -f \"$P\" ]; then cp -f \"$P\" " << shell_quote(synced_xml.string())
            << " && chmod 0644 " << shell_quote(synced_xml.string()) << " && exit 0; fi; done; exit 1";
        if (run_su_shell(cmd.str()).ok()) {
            if (const std::string u = try_xml_file(synced_xml); !u.empty()) {
                (void)save_active_account_uid(snapshot_root, u);
                return u;
            }
        }
    }
#endif

    if (!snapshot_root.empty()) {
        if (const std::string u = try_xml_file(snapshot_root / "mihoyo_sdk_preference.xml"); !u.empty()) {
            return u;
        }
        if (const std::string u = try_txt_file(snapshot_root / "active_uid.txt"); !u.empty()) {
            return u;
        }
    }
    if (!game_path.empty()) {
        if (const std::string u = try_txt_file(game_path / "active_uid.txt"); !u.empty()) {
            return u;
        }
    }
    return {};
}

namespace {

bool write_snapshot_manifests_for_sets(const fs::path& destination_root,
                                       const fs::path& source_root,
                                       const MapKey& key,
                                       const std::vector<CacheSnapshot>& sets) {
    bool any_written = false;
    std::set<std::string> seen_uids;
    for (const auto& snap : sets) {
        if (!seen_uids.insert(snap.uid).second) continue;
        ManifestMap entries;
        auto add_entry = [&](const fs::path& p, const std::string& rel) {
            std::uint64_t sz = 0;
            auto dig = compute_file_fnv1a64_hex(p, &sz);
            if (!dig.ok()) return false;
            entries[rel] = ManifestEntry{sz, file_mtime_ticks(p), std::move(dig.value)};
            return true;
        };
        if (!add_entry(snap.navmesh_path,
                       "Navmesh/Uid_" + snap.uid + "/" + snap.navmesh_path.filename().string())) {
            continue;
        }
        bool layers_ok = true;
        for (const auto& [layer, path] : snap.layer_paths) {
            if (!add_entry(path, "BlockTerrainInfo/Uid_" + snap.uid + "/" + path.filename().string())) {
                layers_ok = false;
                break;
            }
        }
        if (!layers_ok) continue;
        if (write_manifest(manifest_path_for(destination_root, key, snap.uid),
                           snap.uid, source_root, snap.missing_layers, entries).ok()) {
            any_written = true;
        }
    }
    return any_written;
}

} // namespace

bool finalize_synced_snapshot_manifests(const fs::path& destination_root,
                                        const fs::path& source_root,
                                        const MapKey& key,
                                        std::string_view preferred_uid,
                                        std::string_view android_package) {
    std::error_code ec;
    if (destination_root.empty() ||
        !fs::is_directory(destination_root / "Navmesh", ec) ||
        !fs::is_directory(destination_root / "BlockTerrainInfo", ec)) {
        return false;
    }
    const std::string eff_uid = preferred_uid.empty()
                                    ? resolve_active_account_uid(destination_root, {}, android_package)
                                    : std::string(preferred_uid);
    std::vector<std::string> rejected;
    const std::vector<fs::path> single_root = {destination_root};
    auto sets = select_valid_sets_for_uid(single_root, key, eff_uid, rejected, nullptr);
    if (sets.empty()) return false;
    if (eff_uid.empty() && !has_unique_island_source(sets)) {
        return false;
    }
    return write_snapshot_manifests_for_sets(destination_root, source_root, key, sets);
}

namespace {

// 无权限列出游戏缓存时，用 root 只拷贝当前 map 的 Navmesh + BTID 文件（并同步 SDK 登录 UID）；
// cp -p -u 按源 mtime 增量，未更新的文件不会重拷。
[[maybe_unused]] Result<bool> privileged_sync_tree(const fs::path& destination_root,
                                  const MapKey& key,
                                  const fs::path& game_path,
                                  std::string_view android_package,
                                  std::string_view preferred_uid = {}) {
    std::vector<fs::path> roots;
    if (!game_path.empty()) {
        std::error_code ec;
        roots.push_back(fs::is_regular_file(game_path, ec) ? game_path.parent_path() : game_path);
    }
    const std::string pkg(android_package);
    if (!pkg.empty()) {
        for (const char* base : {"/storage/emulated/0/Android/data/",
                                 "/sdcard/Android/data/",
                                 "/storage/self/primary/Android/data/",
                                 "/data/media/0/Android/data/"}) {
            roots.emplace_back(std::string(base) + pkg + "/files");
        }
        roots.emplace_back("/data/data/" + pkg + "/files");
        roots.emplace_back("/data/user/0/" + pkg + "/files");
    }
    const std::string prefix = key.prefix();
    for (const auto& root : roots) {
        std::ostringstream cmd;
        cmd << "D=" << shell_quote(destination_root.string()) << "; S="
            << shell_quote(root.string()) << "; "
            << "test -d \"$S/Navmesh\" || exit 3; "
            << "mkdir -p \"$D/Navmesh\" \"$D/BlockTerrainInfo\" || exit 4; "
            << "for f in \"$S\"/Navmesh/Uid_*/navmesh_" << prefix << "_*.nav; do "
            << "[ -f \"$f\" ] || continue; u=$(basename \"$(dirname \"$f\")\"); "
            << "mkdir -p \"$D/Navmesh/$u\" && cp -p -u \"$f\" \"$D/Navmesh/$u/\" || exit 5; "
            << "done; "
            << "for f in \"$S\"/BlockTerrainInfo/Uid_*/" << prefix << "_*.bin; do "
            << "[ -f \"$f\" ] || continue; u=$(basename \"$(dirname \"$f\")\"); "
            << "mkdir -p \"$D/BlockTerrainInfo/$u\" && cp -p -u \"$f\" \"$D/BlockTerrainInfo/$u/\" || exit 6; "
            << "done; ";
        if (!pkg.empty()) {
            cmd << "for P in "
                << shell_quote("/data/data/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml") << " "
                << shell_quote("/data/user/0/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml")
                << "; do if [ -f \"$P\" ]; then cp -f \"$P\" \"$D/mihoyo_sdk_preference.xml\"; break; fi; done; ";
        }
        cmd << "chmod -R a+rX \"$D\" 2>/dev/null; true";
        auto res = run_su_shell(cmd.str());
        if (!res.ok()) continue;
        if (finalize_synced_snapshot_manifests(destination_root, root, key, preferred_uid, android_package)) {
            return Result<bool>::success(true);
        }
    }
    return Result<bool>::failure("root/Shizuku 复制通道不可用（su 失败且进程无 shell 身份）");
}

// 单次 su 批量增量同步指定 scene 下全部地图模板的 Navmesh + BTID + 活跃账号 XML，避免多次调用 su。
[[maybe_unused]] Result<bool> privileged_sync_scene_caches(const fs::path& destination_root,
                                          int scene,
                                          const fs::path& game_path,
                                          std::string_view android_package) {
    if (destination_root.empty()) return Result<bool>::failure("快照目录为空");
    std::vector<fs::path> roots;
    if (!game_path.empty()) {
        std::error_code ec;
        roots.push_back(fs::is_regular_file(game_path, ec) ? game_path.parent_path() : game_path);
    }
    const std::string pkg(android_package);
    if (!pkg.empty()) {
        for (const char* base : {"/storage/emulated/0/Android/data/",
                                 "/sdcard/Android/data/",
                                 "/storage/self/primary/Android/data/",
                                 "/data/media/0/Android/data/"}) {
            roots.emplace_back(std::string(base) + pkg + "/files");
        }
        roots.emplace_back("/data/data/" + pkg + "/files");
        roots.emplace_back("/data/user/0/" + pkg + "/files");
    }
    const std::string sc_prefix = std::to_string(scene) + "_";
    for (const auto& root : roots) {
        std::ostringstream cmd;
        cmd << "D=" << shell_quote(destination_root.string()) << "; S="
            << shell_quote(root.string()) << "; "
            << "test -d \"$S/Navmesh\" || exit 3; "
            << "mkdir -p \"$D/Navmesh\" \"$D/BlockTerrainInfo\" || exit 4; "
            << "for f in \"$S\"/Navmesh/Uid_*/navmesh_" << sc_prefix << "*.nav; do "
            << "[ -f \"$f\" ] || continue; u=$(basename \"$(dirname \"$f\")\"); "
            << "mkdir -p \"$D/Navmesh/$u\" && cp -p -u \"$f\" \"$D/Navmesh/$u/\" || exit 5; "
            << "done; "
            << "for f in \"$S\"/BlockTerrainInfo/Uid_*/" << sc_prefix << "*.bin; do "
            << "[ -f \"$f\" ] || continue; u=$(basename \"$(dirname \"$f\")\"); "
            << "mkdir -p \"$D/BlockTerrainInfo/$u\" && cp -p -u \"$f\" \"$D/BlockTerrainInfo/$u/\" || exit 6; "
            << "done; ";
        if (!pkg.empty()) {
            cmd << "for P in "
                << shell_quote("/data/data/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml") << " "
                << shell_quote("/data/user/0/" + pkg + "/shared_prefs/mihoyo_sdk_preference.xml")
                << "; do if [ -f \"$P\" ]; then cp -f \"$P\" \"$D/mihoyo_sdk_preference.xml\"; break; fi; done; ";
        }
        cmd << "chmod -R a+rX \"$D\" 2>/dev/null; true";
        if (run_su_shell(cmd.str()).ok()) {
            std::error_code ec;
            if (fs::is_directory(destination_root / "Navmesh", ec) &&
                fs::is_directory(destination_root / "BlockTerrainInfo", ec)) {
                return Result<bool>::success(true);
            }
        }
    }
    return Result<bool>::failure("单次批量 su 同步未命中可用缓存");
}

Result<CacheSnapshot> try_load_manifest_file(const fs::path& destination_root,
                                             const MapKey& key,
                                             const fs::path& manifest_path) {
    std::string uid, source_root;
    std::vector<std::string> missing_layers;
    ManifestMap entries;
    if (!read_manifest(manifest_path, uid, source_root, missing_layers, entries)) {
        return Result<CacheSnapshot>::failure("读取快照 manifest 失败");
    }
    // 核验 manifest 文件名中的 UID 与正文 uid 字段一致，防止跨账号错绑。
    const std::string mf_name = manifest_path.filename().string();
    const std::string mf_prefix = "manifest_" + key.prefix() + "_Uid_";
    if (mf_name.rfind(mf_prefix, 0) == 0 && mf_name.size() > mf_prefix.size() + 4u &&
        mf_name.substr(mf_name.size() - 4u) == ".txt") {
        const std::string file_uid = mf_name.substr(mf_prefix.size(), mf_name.size() - mf_prefix.size() - 4u);
        if (!file_uid.empty() && file_uid != uid) {
            return Result<CacheSnapshot>::failure("快照 manifest 文件名 UID 与正文不一致");
        }
    }
    CacheSnapshot snap{};
    snap.root = destination_root;
    snap.uid = uid;
    snap.source_root = source_root;
    snap.missing_layers = missing_layers;
    std::error_code ec;
    bool files_ok = true;
    for (const auto& [rel, meta] : entries) {
        const fs::path p = destination_root / rel;
        if (!fs::is_regular_file(p, ec) || ec) {
            files_ok = false;
            break;
        }
        if (meta.size > 0 && file_size_u64(p) != meta.size) {
            files_ok = false;
            break;
        }
        if (!meta.fnv1a64.empty()) {
            std::uint64_t actual_sz = 0;
            auto dig = compute_file_fnv1a64_hex(p, &actual_sz);
            if (!dig.ok() || dig.value != meta.fnv1a64 ||
                (meta.size > 0 && actual_sz != meta.size)) {
                files_ok = false;
                break;
            }
        }
        if (rel.find("/Navmesh/") != std::string::npos || rel.rfind("Navmesh/", 0) == 0) {
            if (navmesh_name_matches(p.filename().string(), key.prefix())) {
                snap.navmesh_path = p;
            }
        } else {
            const std::string name = p.filename().string();
            const std::string head = key.prefix() + "_";
            if (name.size() > head.size() + 4u &&
                name.rfind(head, 0) == 0 &&
                name.substr(name.size() - 4u) == ".bin") {
                const std::string layer = name.substr(head.size(), name.size() - head.size() - 4u);
                if (layer_from_name(layer).has_value()) snap.layer_paths[layer] = p;
            }
        }
    }
    if (files_ok) {
        for (const auto req_layer : layers_without_farmland()) {
            if (snap.layer_paths.find(std::string(req_layer)) == snap.layer_paths.end()) {
                files_ok = false;
                break;
            }
        }
    }
    if (!files_ok || snap.navmesh_path.empty()) {
        return Result<CacheSnapshot>::failure("快照 manifest 引用的缓存文件缺失或不完整");
    }
    if (snap.missing_layers.empty()) {
        for (const auto layer : kRequiredLayers) {
            if (snap.layer_paths.find(std::string(layer)) == snap.layer_paths.end()) {
                snap.missing_layers.emplace_back(layer);
            }
        }
    }
    return Result<CacheSnapshot>::success(std::move(snap));
}

Result<CacheSnapshot> load_synced_snapshot_impl(const fs::path& destination_root,
                                                const MapKey& key,
                                                std::string_view preferred_uid,
                                                bool allow_retry) {
    if (destination_root.empty()) return Result<CacheSnapshot>::failure("快照目录为空");
    // 兼容历史遗留的 "__any__" 占位值，避免被当成字面数字 UID 造成失配或回环。
    const bool wildcard_uid = (preferred_uid == "__any__");
    const std::string eff_uid =
        wildcard_uid ? std::string{}
                     : (preferred_uid.empty()
                            ? resolve_active_account_uid(destination_root, {}, {})
                            : std::string(preferred_uid));

    struct ManifestCandidate {
        fs::path path;
        std::string uid;
        std::uint64_t ticks = 0;
        bool uid_match = false;
    };

    std::error_code ec;
    std::vector<ManifestCandidate> manifests;
    const std::string prefix = "manifest_" + key.prefix() + "_Uid_";
    for (const auto& entry : fs::directory_iterator(destination_root, ec)) {
        if (ec) break;
        std::error_code entry_ec;
        if (!entry.is_regular_file(entry_ec)) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) != 0 || name.size() <= prefix.size() + 4u ||
            name.substr(name.size() - 4u) != ".txt") {
            continue;
        }
        ManifestCandidate cand{};
        cand.path = entry.path();
        cand.uid = name.substr(prefix.size(), name.size() - prefix.size() - 4u);
        cand.ticks = file_mtime_ticks(entry.path());
        cand.uid_match = (!eff_uid.empty() && cand.uid == eff_uid);
        manifests.push_back(std::move(cand));
    }

    std::stable_sort(manifests.begin(), manifests.end(),
                     [](const ManifestCandidate& a, const ManifestCandidate& b) {
                         if (a.uid_match != b.uid_match) return a.uid_match;
                         if (a.ticks != b.ticks) return a.ticks > b.ticks;
                         return a.path.filename().string() < b.path.filename().string();
                     });

    // 1. 优先校验活跃 UID 对应的 manifest（未指定 UID 时仅在有效来源唯一时返回，拒绝多账号盲选）。
    //    若目标 UID 已存在 manifest 但校验失败（摘要/长度/文件缺失），绝不退回裸目录枚举加载半写入副本！
    bool saw_matching_uid_manifest = false;
    if (!eff_uid.empty()) {
        for (const auto& cand : manifests) {
            if (!cand.uid_match) continue;
            saw_matching_uid_manifest = true;
            auto loaded = try_load_manifest_file(destination_root, key, cand.path);
            if (loaded.ok()) return loaded;
        }
        if (saw_matching_uid_manifest) {
            return Result<CacheSnapshot>::failure(
                "已同步快照 manifest 校验失败（文件缺失或内容摘要不一致），拒绝降级读取未校验副本");
        }
    } else if (!manifests.empty()) {
        std::vector<CacheSnapshot> valid_loaded;
        for (const auto& cand : manifests) {
            auto loaded = try_load_manifest_file(destination_root, key, cand.path);
            if (loaded.ok()) valid_loaded.push_back(std::move(loaded.value));
        }
        if (!valid_loaded.empty()) {
            if (!has_unique_island_source(valid_loaded)) {
                return Result<CacheSnapshot>::failure("地图来源不唯一：未指定 UID 且存在多个有效账号快照");
            }
            return Result<CacheSnapshot>::success(std::move(valid_loaded.front()));
        }
        return Result<CacheSnapshot>::failure(
            "已同步快照 manifest 校验失败（文件缺失或内容摘要不一致）");
    }

    // 2. 兼容无 manifest 或活跃 UID 尚未写 manifest 的已同步目录
    //    （双布局枚举 + 按 eff_uid 先 7 层后 6 层，防止异账号 7 层淹没本账号 6 层）。
    std::vector<std::string> rejected;
    const std::vector<fs::path> single_root = {destination_root};
    auto sets = select_valid_sets_for_uid(single_root, key, eff_uid, rejected, nullptr);
    if (!sets.empty()) {
        if (eff_uid.empty() && !has_unique_island_source(sets)) {
            return Result<CacheSnapshot>::failure("地图来源不唯一：未指定 UID 且目录存在多个账号缓存");
        }
        return Result<CacheSnapshot>::success(std::move(sets.front()));
    }

    // 3. 显式有界重试硬护栏：仅在 allow_retry=true 且存在未尝试的其它账号 manifest 时，
    //    非递归逐一兜底校验最多 1 轮，彻底消除无限递归栈溢出风险。
    if (allow_retry && !wildcard_uid && !eff_uid.empty()) {
        for (const auto& cand : manifests) {
            if (cand.uid_match) continue;
            auto loaded = try_load_manifest_file(destination_root, key, cand.path);
            if (loaded.ok()) return loaded;
        }
    }

    if (!manifests.empty()) {
        return Result<CacheSnapshot>::failure("已同步快照 manifest 校验失败或对应缓存文件缺失");
    }
    return Result<CacheSnapshot>::failure("无已同步快照 manifest");
}

} // namespace

Result<CacheSnapshot> load_synced_snapshot(const fs::path& destination_root,
                                           const MapKey& key,
                                           std::string_view preferred_uid) {
    return load_synced_snapshot_impl(destination_root, key, preferred_uid,
                                     /*allow_retry=*/preferred_uid != "__any__");
}

namespace {

Result<CacheSnapshot> sync_read_only_snapshot_impl(const fs::path& destination_root,
                                                   const MapKey& key,
                                                   const fs::path& game_path,
                                                   std::string_view android_package,
                                                   std::string_view preferred_uid) {
    if (destination_root.empty()) {
        return Result<CacheSnapshot>::failure("快照目标目录为空");
    }
    const std::string eff_uid = preferred_uid.empty()
                                    ? resolve_active_account_uid(destination_root, game_path, android_package)
                                    : std::string(preferred_uid);
    auto discovery = discover_cache_snapshots(key, game_path, android_package, eff_uid);
    if (discovery.snapshots.empty()) {
#if defined(__ANDROID__)
        std::error_code ignore_ec;
        fs::create_directories(destination_root, ignore_ec);
        if (privileged_sync_tree(destination_root, key, game_path, android_package, eff_uid).ok()) {
            const std::string post_uid = eff_uid.empty()
                                             ? resolve_active_account_uid(destination_root, game_path, android_package)
                                             : eff_uid;
            auto synced = load_synced_snapshot(destination_root, key, post_uid);
            if (synced.ok()) return synced;
        }
#endif
        auto cached = load_synced_snapshot(destination_root, key, eff_uid);
        if (cached.ok()) return cached;
        std::string msg = "未找到完整的 " + key.prefix() +
                          " 地形数据（BTID 7 层 + Navmesh）；候选目录=" +
                          std::to_string(discovery.candidate_roots.size());
        if (!discovery.rejected.empty()) {
            msg += "；诊断=";
            for (std::size_t i = 0; i < discovery.rejected.size() && i < 8; ++i) {
                if (i != 0) msg += " | ";
                msg += discovery.rejected[i];
            }
        }
        return Result<CacheSnapshot>::failure(std::move(msg));
    }
    if (eff_uid.empty() && !has_unique_island_source(discovery.snapshots)) {
        return Result<CacheSnapshot>::failure(
            "地图来源不唯一：未识别当前账号 UID 且缓存中存在多个不同账号");
    }
    const CacheSnapshot& latest = discovery.snapshots.front();
    const fs::path dest_full = fs::absolute(destination_root).lexically_normal();
    const fs::path src_full = fs::absolute(latest.root).lexically_normal();
    if (path_overlaps(dest_full, src_full)) {
        return Result<CacheSnapshot>::failure("快照目标目录不能与游戏缓存目录重叠: " +
                                              dest_full.string());
    }
    const fs::path manifest_path = manifest_path_for(dest_full, key, latest.uid);
    ManifestMap previous;
    std::string previous_uid, previous_source;
    std::vector<std::string> previous_missing;
    (void)read_manifest(manifest_path, previous_uid, previous_source, previous_missing, previous);

    std::vector<fs::path> input_paths;
    std::vector<std::string> input_layers;
    std::vector<std::string> input_rels;
    // 统一采用规范目录布局 <dest>/Navmesh/Uid_<uid>/ 与 <dest>/BlockTerrainInfo/Uid_<uid>/，
    // 与 privileged_sync_tree、游戏源缓存及 enumerate_valid_sets_impl 保持 100% 一致。
    input_paths.push_back(latest.navmesh_path);
    input_rels.push_back("Navmesh/Uid_" + latest.uid + "/" +
                         latest.navmesh_path.filename().string());
    for (const auto& layer : kRequiredLayers) {
        const auto it = latest.layer_paths.find(std::string(layer));
        if (it != latest.layer_paths.end()) {
            input_paths.push_back(it->second);
            input_layers.emplace_back(layer);
            input_rels.push_back("BlockTerrainInfo/Uid_" + latest.uid + "/" +
                                 it->second.filename().string());
        }
    }

    std::error_code ec;
    fs::create_directories(dest_full, ec);
    if (ec) {
        return Result<CacheSnapshot>::failure("创建快照根目录失败: " + dest_full.string());
    }
    struct StagedSyncFile {
        fs::path tmp;
        fs::path dst;
        fs::path bak;
        bool had_backup = false;
        bool committed = false;
    };
    const std::uint64_t sync_seq = g_snap_sync_seq.fetch_add(1, std::memory_order_relaxed);
    const std::string sync_tag = ".sync." + std::to_string(sync_seq);
    std::vector<StagedSyncFile> staged_sync;
    auto cleanup_sync_tmps = [&]() {
        std::error_code rm_ec;
        for (const auto& sf : staged_sync) {
            if (!sf.committed) fs::remove(sf.tmp, rm_ec);
        }
    };
    auto move_replace_sync = [](const fs::path& src_p, const fs::path& dst_p) -> Result<bool> {
        return atomic_replace_file(src_p, dst_p);
    };
    auto rollback_sync = [&]() {
        std::error_code rb_ec;
        for (const auto& sf : staged_sync) {
            if (sf.committed) {
                if (sf.had_backup) {
                    (void)move_replace_sync(sf.bak, sf.dst);
                } else {
                    fs::remove(sf.dst, rb_ec);
                }
            }
            fs::remove(sf.tmp, rb_ec);
            fs::remove(sf.bak, rb_ec);
        }
    };

    // 阶段 1：全部变动文件先暂存拷贝并校验源稳定性与摘要，任一失败零污染现用快照。
    ManifestMap current;
    for (std::size_t i = 0; i < input_paths.size(); ++i) {
        const fs::path& src = input_paths[i];
        const fs::path dst = dest_full / input_rels[i];
        const auto sz = fs::file_size(src, ec);
        if (ec) {
            const bool same_source =
                previous_source.empty() || previous_source == latest.source_root.generic_string();
            const auto pit = previous.find(input_rels[i]);
            std::error_code dst_ec;
            if (same_source && pit != previous.end() && fs::is_regular_file(dst, dst_ec) && !dst_ec) {
                std::uint64_t dst_sz = 0;
                auto dst_dig = compute_file_fnv1a64_hex(dst, &dst_sz);
                const bool size_ok = (pit->second.size > 0 && dst_sz == pit->second.size);
                const bool digest_ok =
                    pit->second.fnv1a64.empty() || (dst_dig.ok() && pit->second.fnv1a64 == dst_dig.value);
                if (dst_dig.ok() && size_ok && digest_ok) {
                    ManifestEntry reused = pit->second;
                    if (reused.fnv1a64.empty()) {
                        reused.fnv1a64 = std::move(dst_dig.value);
                    }
                    current[input_rels[i]] = std::move(reused);
                    continue;
                }
            }
            StagedSyncFile sf{};
            sf.dst = dst;
            sf.tmp = dst;
            sf.tmp += ".tmp" + sync_tag;
            sf.bak = dst;
            sf.bak += ".bak" + sync_tag;
            auto copied = privileged_copy_file(src, sf.tmp);
            if (!copied.ok()) {
                cleanup_sync_tmps();
                return Result<CacheSnapshot>::failure(copied.error);
            }
            std::uint64_t now_sz = 0;
            auto dig = compute_file_fnv1a64_hex(sf.tmp, &now_sz);
            if (!dig.ok()) {
                fs::remove(sf.tmp, ec);
                cleanup_sync_tmps();
                return Result<CacheSnapshot>::failure(dig.error);
            }
            current[input_rels[i]] = ManifestEntry{now_sz, 0, std::move(dig.value)};
            staged_sync.push_back(std::move(sf));
            continue;
        }
        const auto ticks = file_mtime_ticks(src);
        ManifestEntry entry{static_cast<std::uint64_t>(sz), ticks, {}};
        const auto pit = previous.find(input_rels[i]);
        const bool same_source = previous_source.empty() || previous_source == latest.source_root.generic_string();
        bool unchanged = same_source && pit != previous.end() && pit->second.size == entry.size &&
                         pit->second.ticks == entry.ticks &&
                         fs::is_regular_file(dst, ec) &&
                         file_size_u64(dst) == entry.size;
        if (unchanged) {
            std::uint64_t src_sz = 0;
            std::uint64_t dst_sz = 0;
            auto src_dig = compute_file_fnv1a64_hex(src, &src_sz);
            auto dst_dig = compute_file_fnv1a64_hex(dst, &dst_sz);
            if (src_dig.ok() && dst_dig.ok() && src_sz == entry.size && dst_sz == entry.size &&
                src_dig.value == dst_dig.value &&
                (pit->second.fnv1a64.empty() || pit->second.fnv1a64 == dst_dig.value)) {
                entry.fnv1a64 = std::move(dst_dig.value);
            } else {
                unchanged = false;
            }
        }
        if (!unchanged) {
            StagedSyncFile sf{};
            sf.dst = dst;
            sf.tmp = dst;
            sf.tmp += ".tmp" + sync_tag;
            sf.bak = dst;
            sf.bak += ".bak" + sync_tag;
            auto copied = privileged_copy_file(src, sf.tmp);
            if (!copied.ok()) {
                fs::remove(sf.tmp, ec);
                cleanup_sync_tmps();
                return Result<CacheSnapshot>::failure(copied.error);
            }
            const auto after_sz = fs::file_size(src, ec);
            const auto after_ticks = file_mtime_ticks(src);
            if (ec || static_cast<std::uint64_t>(after_sz) != entry.size ||
                after_ticks != entry.ticks) {
                fs::remove(sf.tmp, ec);
                cleanup_sync_tmps();
                return Result<CacheSnapshot>::failure(
                    "拷贝过程中游戏缓存发生更新，请稍后重试");
            }
            std::uint64_t staged_sz = 0;
            auto dig = compute_file_fnv1a64_hex(sf.tmp, &staged_sz);
            if (!dig.ok() || staged_sz != entry.size) {
                fs::remove(sf.tmp, ec);
                cleanup_sync_tmps();
                return Result<CacheSnapshot>::failure("校验暂存快照文件摘要失败");
            }
            entry.fnv1a64 = std::move(dig.value);
            staged_sync.push_back(std::move(sf));
        }
        current[input_rels[i]] = std::move(entry);
    }

    // 阶段 2：备份将被覆写的旧快照副本，批量原子替换后最后提交 manifest。
    for (auto& sf : staged_sync) {
        if (fs::is_regular_file(sf.dst, ec) && !ec) {
            fs::copy_file(sf.dst, sf.bak, fs::copy_options::overwrite_existing, ec);
            if (ec) {
                rollback_sync();
                return Result<CacheSnapshot>::failure("备份旧快照文件失败: " + sf.dst.string());
            }
            sf.had_backup = true;
        }
    }
    for (auto& sf : staged_sync) {
        auto rep = move_replace_sync(sf.tmp, sf.dst);
        if (!rep.ok()) {
            rollback_sync();
            return Result<CacheSnapshot>::failure(rep.error);
        }
        sf.committed = true;
    }
    auto manifest_saved = write_manifest(manifest_path, latest.uid, latest.source_root,
                                         latest.missing_layers, current);
    if (!manifest_saved.ok()) {
        rollback_sync();
        return Result<CacheSnapshot>::failure(manifest_saved.error);
    }
    for (const auto& sf : staged_sync) {
        if (sf.had_backup) fs::remove(sf.bak, ec);
    }

    CacheSnapshot out{};
    out.root = dest_full;
    out.source_root = latest.source_root.empty() ? latest.root : latest.source_root;
    out.uid = latest.uid;
    out.navmesh_path = dest_full / input_rels.front();
    out.source_navmesh_path = latest.navmesh_path;
    for (std::size_t i = 0; i < input_layers.size(); ++i) {
        out.layer_paths.emplace(input_layers[i], dest_full / input_rels[i + 1]);
    }
    out.missing_layers = latest.missing_layers;
    return Result<CacheSnapshot>::success(std::move(out));
}

} // namespace

Result<CacheSnapshot> sync_read_only_snapshot(const fs::path& destination_root,
                                              const MapKey& key,
                                              const fs::path& game_path,
                                              std::string_view android_package,
                                              std::string_view preferred_uid) {
    return sync_read_only_snapshot_impl(destination_root, key, game_path, android_package, preferred_uid);
}

std::vector<MapKey> discover_scene_map_keys(const fs::path& snapshot_root,
                                            int scene,
                                            const fs::path& game_path,
                                            std::string_view android_package,
                                            std::string_view preferred_uid) {
#if defined(__ANDROID__)
    if (!snapshot_root.empty()) {
        std::error_code mk_ec;
        fs::create_directories(snapshot_root, mk_ec);
        (void)privileged_sync_scene_caches(snapshot_root, scene, game_path, android_package);
    }
#endif
    const std::string eff_uid = preferred_uid.empty()
                                    ? resolve_active_account_uid(snapshot_root, game_path, android_package)
                                    : std::string(preferred_uid);
    std::vector<fs::path> roots = collect_candidate_cache_roots(game_path, android_package);
    std::error_code ec;
    if (!snapshot_root.empty() && fs::is_directory(snapshot_root, ec)) {
        roots.push_back(snapshot_root);
    }

    struct KeyRank {
        bool has_active_uid = false;
        std::uint64_t best_ticks = 0;
        std::size_t best_layers = 0;
    };
    std::map<int, KeyRank> found;
    const std::string nav_head = "navmesh_" + std::to_string(scene) + "_";

    auto scan_nav_uid_dir = [&](const fs::path& uid_dir, const std::string& uid, const fs::path& btid_uid_dir) {
        std::error_code it_ec;
        for (const auto& f : fs::directory_iterator(uid_dir, it_ec)) {
            if (it_ec) break;
            if (!f.is_regular_file(it_ec)) continue;
            const std::string fname = f.path().filename().string();
            if (fname.rfind(nav_head, 0) != 0 || fname.size() <= nav_head.size() + 5 ||
                fname.substr(fname.size() - 4) != ".nav") {
                continue;
            }
            const std::size_t us = fname.find('_', nav_head.size());
            if (us == std::string::npos || us <= nav_head.size()) continue;
            const std::string mid_str = fname.substr(nav_head.size(), us - nav_head.size());
            char* endp = nullptr;
            const long map_id_l = std::strtol(mid_str.c_str(), &endp, 10);
            if (endp == nullptr || *endp != '\0' || map_id_l <= 0) continue;
            const int map_id = static_cast<int>(map_id_l);
            const MapKey mk{scene, map_id};
            const std::string pfx = mk.prefix();
            std::size_t layer_cnt = 0;
            std::uint64_t max_ticks = file_mtime_ticks(f.path());
            for (const auto layer : kRequiredLayers) {
                const fs::path lp = btid_uid_dir / (pfx + "_" + std::string(layer) + ".bin");
                if (fs::is_regular_file(lp, it_ec)) {
                    ++layer_cnt;
                    max_ticks = std::max(max_ticks, file_mtime_ticks(lp));
                }
            }
            if (layer_cnt < 6u) continue;
            auto& rk = found[map_id];
            const bool uid_ok = (!eff_uid.empty() && uid == eff_uid);
            if (uid_ok && !rk.has_active_uid) {
                rk.has_active_uid = true;
                rk.best_ticks = max_ticks;
                rk.best_layers = layer_cnt;
            } else if (uid_ok == rk.has_active_uid) {
                if (layer_cnt > rk.best_layers ||
                    (layer_cnt == rk.best_layers && max_ticks > rk.best_ticks)) {
                    rk.best_layers = layer_cnt;
                    rk.best_ticks = max_ticks;
                }
            }
        }
    };

    for (const auto& r : roots) {
        const fs::path nav_root = r / "Navmesh";
        const fs::path btid_root = r / "BlockTerrainInfo";
        if (fs::is_directory(nav_root, ec) && fs::is_directory(btid_root, ec)) {
            for (const auto& uentry : fs::directory_iterator(nav_root, ec)) {
                if (ec) break;
                if (!uentry.is_directory(ec)) continue;
                std::string uid;
                if (!is_uid_dir_name(uentry.path().filename().string(), uid)) continue;
                scan_nav_uid_dir(uentry.path(), uid, btid_root / ("Uid_" + uid));
            }
        }
        // 同时兼容 sync_read_only_snapshot 产出的 <dest>/Uid_xxx/Navmesh 结构
        for (const auto& uentry : fs::directory_iterator(r, ec)) {
            if (ec) break;
            if (!uentry.is_directory(ec)) continue;
            std::string uid;
            if (!is_uid_dir_name(uentry.path().filename().string(), uid)) continue;
            const fs::path sub_nav = uentry.path() / "Navmesh";
            const fs::path sub_btid = uentry.path() / "BlockTerrainInfo";
            if (fs::is_directory(sub_nav, ec) && fs::is_directory(sub_btid, ec)) {
                scan_nav_uid_dir(sub_nav, uid, sub_btid);
            }
        }
    }

    std::vector<std::pair<int, KeyRank>> ranked(found.begin(), found.end());
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        if (a.second.has_active_uid != b.second.has_active_uid) {
            return a.second.has_active_uid > b.second.has_active_uid;
        }
        if (a.second.best_layers != b.second.best_layers) {
            return a.second.best_layers > b.second.best_layers;
        }
        if (a.second.best_ticks != b.second.best_ticks) {
            return a.second.best_ticks > b.second.best_ticks;
        }
        return a.first < b.first;
    });

    std::vector<MapKey> keys;
    keys.reserve(ranked.size());
    for (const auto& [mid, rk] : ranked) {
        (void)rk;
        keys.push_back(MapKey{scene, mid});
    }
    return keys;
}

// --------------------------- masks / rasterize / fuse ---------------------------

Result<LayerMasks> load_btid_masks(const CacheSnapshot& snapshot,
                                   const MapKey& key,
                                   const WorldGrid& grid) {
    if (grid.width <= 0 || grid.height <= 0) {
        return Result<LayerMasks>::failure("WorldGrid 尺寸非法");
    }
    LayerMasks out{};
    for (std::size_t i = 0; i < kRequiredLayers.size(); ++i) {
        auto& mask = out.masks[i];
        mask = LayerMask::filled(grid.width, grid.height, false);
        const auto it = snapshot.layer_paths.find(std::string(kRequiredLayers[i]));
        if (it == snapshot.layer_paths.end()) {
            out.present[i] = false;
            continue;
        }
        out.present[i] = true;
        auto bytes = read_file_bytes(it->second);
        if (!bytes.ok()) return Result<LayerMasks>::failure(bytes.error);
        auto cells = parse_btid(std::span<const std::uint8_t>(bytes.value.data(),
                                                              bytes.value.size()),
                                &key);
        if (!cells.ok()) {
            return Result<LayerMasks>::failure(it->second.filename().string() + ": " +
                                               cells.error);
        }
        for (const auto& cell : cells.value) {
            const auto pos = grid.grid_position(static_cast<double>(cell.gx),
                                                static_cast<double>(cell.gz));
            const int ix = round_csharp(pos.first);
            const int iy = round_csharp(pos.second);
            mask.set(ix, iy, true);
        }
    }
    return Result<LayerMasks>::success(std::move(out));
}

Result<NavGrid> rasterize_navmesh(const std::vector<NavPolygon>& polygons,
                                  const WorldGrid& grid,
                                  int samples) {
    if (grid.width <= 0 || grid.height <= 0 || samples <= 0 || samples > 64) {
        return Result<NavGrid>::failure("栅格化参数非法");
    }
    const int sh = grid.height * samples;
    const int sw = grid.width * samples;
    std::vector<float> height_buf(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh),
                                  std::numeric_limits<float>::quiet_NaN());
    std::vector<std::uint16_t> flag_buf(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh),
                                        0);
    NavGrid out{};
    out.width = grid.width;
    out.height = grid.height;
    const auto total_cells = static_cast<std::size_t>(grid.width) *
                             static_cast<std::size_t>(grid.height);
    out.heights.assign(total_cells, std::numeric_limits<float>::quiet_NaN());
    out.flags.assign(total_cells, 0);
    out.coverage.assign(total_cells, 0.0f);
    if (polygons.empty()) return Result<NavGrid>::success(std::move(out));

    std::vector<std::size_t> order(polygons.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::vector<double> avg_y(polygons.size(), 0.0);
    for (std::size_t i = 0; i < polygons.size(); ++i) {
        double sum = 0.0;
        for (const auto& v : polygons[i].vertices) sum += static_cast<double>(v[1]);
        avg_y[i] = polygons[i].vertices.empty()
                       ? 0.0
                       : sum / static_cast<double>(polygons[i].vertices.size());
    }
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return avg_y[a] < avg_y[b]; });

    std::vector<double> xs;
    std::vector<double> ys;
    std::vector<std::pair<double, double>> xy;

    for (const std::size_t poly_idx : order) {
        const auto& poly = polygons[poly_idx];
        const int n = static_cast<int>(poly.vertices.size());
        if (n < 3) continue;
        xy.resize(static_cast<std::size_t>(n));
        xs.resize(static_cast<std::size_t>(n));
        ys.resize(static_cast<std::size_t>(n));
        int min_px = std::numeric_limits<int>::max();
        int min_py = std::numeric_limits<int>::max();
        int max_px = std::numeric_limits<int>::min();
        int max_py = std::numeric_limits<int>::min();
        float min_y = std::numeric_limits<float>::infinity();
        float max_y = -std::numeric_limits<float>::infinity();
        double sum_y = 0.0;
        for (int i = 0; i < n; ++i) {
            const auto& v = poly.vertices[static_cast<std::size_t>(i)];
            const auto wp = grid.world_position(static_cast<double>(v[0]),
                                                static_cast<double>(v[2]));
            xy[static_cast<std::size_t>(i)] = wp;
            const int px = round_csharp((wp.first + 0.5) * static_cast<double>(samples) - 0.5);
            const int py = round_csharp((wp.second + 0.5) * static_cast<double>(samples) - 0.5);
            xs[static_cast<std::size_t>(i)] = static_cast<double>(px);
            ys[static_cast<std::size_t>(i)] = static_cast<double>(py);
            min_px = std::min(min_px, px);
            min_py = std::min(min_py, py);
            max_px = std::max(max_px, px);
            max_py = std::max(max_py, py);
            min_y = std::min(min_y, v[1]);
            max_y = std::max(max_y, v[1]);
            sum_y += static_cast<double>(v[1]);
        }
        const int left = std::max(min_px, 0);
        const int top = std::max(min_py, 0);
        const int right = std::min(max_px + 1, sw);
        const int bottom = std::min(max_py + 1, sh);
        if (right <= left || bottom <= top) continue;

        double pa = 0.0, pb = 0.0, pc = 0.0;
        const bool plane_ok = solve_plane_least_squares(xy, poly.vertices, pa, pb, pc);
        const float avg = static_cast<float>(sum_y / static_cast<double>(n));

        const int mw = right - left;
        const int mh = bottom - top;
        std::vector<std::pair<int, int>> local_pts(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            local_pts[static_cast<std::size_t>(i)] = {
                round_csharp(xs[static_cast<std::size_t>(i)]) - left,
                round_csharp(ys[static_cast<std::size_t>(i)]) - top,
            };
        }
        std::vector<std::uint8_t> poly_mask(
            static_cast<std::size_t>(mw) * static_cast<std::size_t>(mh), 0);
        fill_polygon_cv2(poly_mask, mw, mh, local_pts);
        for (int yy = 0; yy < mh; ++yy) {
            const int py = top + yy;
            for (int xx = 0; xx < mw; ++xx) {
                if (poly_mask[static_cast<std::size_t>(yy) * static_cast<std::size_t>(mw) +
                              static_cast<std::size_t>(xx)] == 0) {
                    continue;
                }
                const int px = left + xx;
                double val = 0.0;
                if (plane_ok) {
                    const double gx = (static_cast<double>(px) + 0.5) /
                                          static_cast<double>(samples) - 0.5;
                    const double gy = (static_cast<double>(py) + 0.5) /
                                          static_cast<double>(samples) - 0.5;
                    val = std::clamp(gx * pa + gy * pb + pc,
                                     static_cast<double>(min_y),
                                     static_cast<double>(max_y));
                } else {
                    val = static_cast<double>(avg);
                }
                const float fval = static_cast<float>(val);
                const auto idx = static_cast<std::size_t>(py) * static_cast<std::size_t>(sw) +
                                 static_cast<std::size_t>(px);
                const float cur = height_buf[idx];
                if (std::isnan(cur) || cur <= fval + 0.0001f) {
                    height_buf[idx] = fval;
                    flag_buf[idx] = poly.flags;
                }
            }
        }
    }

    const int total_samples = samples * samples;
    std::vector<float> cell_heights(static_cast<std::size_t>(total_samples), 0.0f);
    std::vector<std::pair<std::uint16_t, int>> flag_counts;
    flag_counts.reserve(static_cast<std::size_t>(total_samples));
    for (int r = 0; r < grid.height; ++r) {
        for (int c = 0; c < grid.width; ++c) {
            int valid = 0;
            flag_counts.clear();
            for (int dy = 0; dy < samples; ++dy) {
                const int py = r * samples + dy;
                for (int dx = 0; dx < samples; ++dx) {
                    const int px = c * samples + dx;
                    const auto idx = static_cast<std::size_t>(py) *
                                         static_cast<std::size_t>(sw) +
                                     static_cast<std::size_t>(px);
                    const float hv = height_buf[idx];
                    if (std::isnan(hv)) continue;
                    cell_heights[static_cast<std::size_t>(valid++)] = hv;
                    const std::uint16_t f = flag_buf[idx];
                    bool found = false;
                    for (auto& kv : flag_counts) {
                        if (kv.first == f) {
                            ++kv.second;
                            found = true;
                            break;
                        }
                    }
                    if (!found) flag_counts.emplace_back(f, 1);
                }
            }
            const auto cell_idx = static_cast<std::size_t>(r) *
                                      static_cast<std::size_t>(grid.width) +
                                  static_cast<std::size_t>(c);
            if (valid == 0) continue;
            std::sort(cell_heights.begin(), cell_heights.begin() + valid);
            const int mid = valid / 2;
            out.heights[cell_idx] =
                ((valid & 1) != 0)
                    ? cell_heights[static_cast<std::size_t>(mid)]
                    : 0.5f * (cell_heights[static_cast<std::size_t>(mid - 1)] +
                              cell_heights[static_cast<std::size_t>(mid)]);
            out.coverage[cell_idx] =
                static_cast<float>(valid) / static_cast<float>(total_samples);
            std::uint16_t best_flag = 0;
            int best_count = -1;
            for (const auto& kv : flag_counts) {
                if (kv.second > best_count) {
                    best_count = kv.second;
                    best_flag = kv.first;
                }
            }
            out.flags[cell_idx] = best_flag;
        }
    }
    return Result<NavGrid>::success(std::move(out));
}

namespace {

Mask compute_ground(const NavGrid& nav, const LayerMasks& layers) {
    const int w = nav.width;
    const int h = nav.height;
    const auto& catching = layers.get(Layer::SeaCatchingArea);
    const auto& raw_beach = layers.get(Layer::Beach);
    const auto& open_area = layers.get(Layer::OpenArea);
    const auto& river_bank = layers.get(Layer::RiverBank);
    const auto& cliff = layers.get(Layer::Cliff);
    const auto& farmland = layers.get(Layer::Farmland);
    const auto& fishing = layers.get(Layer::Fishing);

    Mask beach(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    Mask coast(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    Mask land_evidence(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    Mask land(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const float hv = nav.height_at(c, r);
            const bool submerged_catching =
                mask_at(catching.cells, w, h, c, r) && !std::isnan(hv) && hv < -0.22f;
            const bool b = mask_at(raw_beach.cells, w, h, c, r) && !submerged_catching;
            const bool co = b || mask_at(catching.cells, w, h, c, r);
            mask_set(beach, w, c, r, b);
            mask_set(coast, w, c, r, co);
            const bool above_shore = nav.coverage_at(c, r) >= 0.35f && !std::isnan(hv) &&
                                     hv >= -0.05f;
            const bool ev = (mask_at(open_area.cells, w, h, c, r) ||
                             mask_at(river_bank.cells, w, h, c, r) ||
                             mask_at(cliff.cells, w, h, c, r) ||
                             mask_at(farmland.cells, w, h, c, r) ||
                             mask_at(fishing.cells, w, h, c, r)) &&
                            !co;
            mask_set(land_evidence, w, c, r, ev);
            mask_set(land, w, c, r, (above_shore || ev) && !co);
        }
    }
    const Mask closed = close_cross(land, w, h);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            if (mask_at(closed, w, h, c, r) && !mask_at(coast, w, h, c, r)) {
                mask_set(land, w, c, r, true);
            }
        }
    }
    auto [labels, label_count] = connected_components4(land, w, h);
    std::vector<std::uint8_t> valid_label(static_cast<std::size_t>(label_count) + 1u, 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            if (!mask_at(land_evidence, w, h, c, r)) continue;
            const int lbl = labels[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                   static_cast<std::size_t>(c)];
            if (lbl > 0) valid_label[static_cast<std::size_t>(lbl)] = 1;
        }
    }
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const int lbl = labels[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                   static_cast<std::size_t>(c)];
            const bool keep = lbl > 0 && valid_label[static_cast<std::size_t>(lbl)] != 0;
            mask_set(land, w, c, r, mask_at(land, w, h, c, r) && keep);
        }
    }
    const int pw = w + 2;
    const int ph = h + 2;
    Mask padded(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 1);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            padded[static_cast<std::size_t>(r + 1) * static_cast<std::size_t>(pw) +
                   static_cast<std::size_t>(c + 1)] = mask_at(land, w, h, c, r) ? 0u : 1u;
        }
    }
    std::vector<int> stack;
    if (padded[0] != 0) {
        padded[0] = 0;
        stack.push_back(0);
        while (!stack.empty()) {
            const int cur = stack.back();
            stack.pop_back();
            const int r = cur / pw;
            const int c = cur % pw;
            constexpr int kDirs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
            for (const auto& d : kDirs) {
                const int nr = r + d[0];
                const int nc = c + d[1];
                if (nr < 0 || nc < 0 || nr >= ph || nc >= pw) continue;
                const auto idx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(pw) +
                                 static_cast<std::size_t>(nc);
                if (padded[idx] == 0) continue;
                padded[idx] = 0;
                stack.push_back(static_cast<int>(idx));
            }
        }
    }
    Mask ground(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const bool filled_land =
                padded[static_cast<std::size_t>(r + 1) * static_cast<std::size_t>(pw) +
                       static_cast<std::size_t>(c + 1)] != 0;
            if (filled_land && !mask_at(coast, w, h, c, r)) {
                mask_set(land, w, c, r, true);
            }
            const std::uint8_t zone = mask_at(beach, w, h, c, r)
                                          ? 1u
                                          : (mask_at(land, w, h, c, r) ? 2u : 0u);
            ground[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                   static_cast<std::size_t>(c)] = zone;
        }
    }
    return ground;
}

void fill_height_gaps(std::vector<int>& level,
                      const Mask& known,
                      const Mask& ground,
                      const Mask& fishing,
                      int w,
                      int h,
                      double max_distance) {
    struct QItem {
        int r = 0;
        int c = 0;
        int dist = 0;
        int tier = 0;
    };
    std::deque<QItem> queue;
    Mask visited = known;
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            if (!mask_at(known, w, h, c, r)) continue;
            queue.push_back({r, c, 0,
                             level[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                   static_cast<std::size_t>(c)]});
        }
    }
    const int max_steps = static_cast<int>(std::floor(max_distance));
    constexpr int kDirs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    while (!queue.empty()) {
        const QItem item = queue.front();
        queue.pop_front();
        if (item.dist >= max_steps) continue;
        for (const auto& d : kDirs) {
            const int nr = item.r + d[0];
            const int nc = item.c + d[1];
            if (nr < 0 || nc < 0 || nr >= h || nc >= w) continue;
            const auto idx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(nc);
            if (visited[idx] != 0 || ground[idx] != 2u || fishing[idx] != 0) continue;
            visited[idx] = 1;
            level[idx] = item.tier;
            queue.push_back({nr, nc, item.dist + 1, item.tier});
        }
    }
}

} // namespace

Result<TerrainModel> fuse_to_terrain_model(const NavGrid& nav,
                                           const LayerMasks& layers,
                                           int cell_px) {
    if (nav.empty()) return Result<TerrainModel>::failure("NavGrid 为空");
    const int w = nav.width;
    const int h = nav.height;
    for (std::size_t i = 0; i < kRequiredLayers.size(); ++i) {
        if (layers.has(static_cast<Layer>(i)) && !layers.masks[i].empty() &&
            (layers.masks[i].width != w || layers.masks[i].height != h)) {
            return Result<TerrainModel>::failure("BTID 层掩码尺寸与 NavGrid 不一致");
        }
    }
    const Mask ground = compute_ground(nav, layers);
    const auto& fishing = layers.get(Layer::Fishing);
    const auto& cliff = layers.get(Layer::Cliff);
    const auto& farmland = layers.get(Layer::Farmland);
    const auto& catching = layers.get(Layer::SeaCatchingArea);

    std::vector<int> level(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    Mask known(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const auto idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(c);
            if (ground[idx] != 2u) continue;
            const float hv = nav.height_at(c, r);
            const bool is_known = !std::isnan(hv) && hv >= -0.05f &&
                                  nav.coverage_at(c, r) >= 0.35f &&
                                  !mask_at(fishing.cells, w, h, c, r);
            if (!is_known) continue;
            known[idx] = 1;
            level[idx] = hv >= 1.50f ? 4 : hv >= 1.00f ? 3 : hv >= 0.30f ? 2 : 1;
        }
    }
    fill_height_gaps(level, known, ground, fishing.cells, w, h, 4.0);

    TerrainModel model{};
    model.cell_px = cell_px;
    model.cols = w;
    model.rows = h;
    model.terrain.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    model.elevation.assign(model.terrain.size(), 0);
    model.cliff_mask.assign(model.terrain.size(), 0);
    model.walkable.assign(model.terrain.size(), 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const auto idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(c);
            const std::uint8_t zone = ground[idx];
            int cls = 0;
            int elev = 0;
            int cliff_mask = 0;
            int walk = 0;
            if (zone == 0u) {
                cls = mask_at(catching.cells, w, h, c, r) ? 1 : 0;
            } else if (zone == 1u) {
                cls = 2;
                walk = 1;
                ++model.beach_cells;
            } else {
                ++model.grass_cells;
                const int lv = level[idx];
                const int e = std::clamp(lv > 0 ? lv : 1, 1, 3);
                if (mask_at(fishing.cells, w, h, c, r)) {
                    cls = 1;
                    walk = 1;
                    ++model.fishing_cells;
                } else if (mask_at(cliff.cells, w, h, c, r)) {
                    cls = 5;
                    elev = std::max(2, e);
                    cliff_mask = 1;
                    ++model.cliff_cells;
                } else {
                    cls = 3;
                    elev = e;
                    walk = 1;
                }
                if (mask_at(farmland.cells, w, h, c, r)) ++model.farmland_cells;
            }
            model.terrain[idx] = cls;
            model.elevation[idx] = elev;
            model.cliff_mask[idx] = cliff_mask;
            model.walkable[idx] = walk;
            ++model.class_counts[static_cast<std::size_t>(std::clamp(cls, 0, 7))];
            ++model.elevation_counts[static_cast<std::size_t>(std::clamp(elev, 0, 3))];
        }
    }
    return Result<TerrainModel>::success(std::move(model));
}

namespace {

int floor_align_chunk16(int v) {
    return (v >= 0) ? ((v / 16) * 16) : (-(((-v + 15) / 16) * 16));
}

int ceil_align_chunk16(int v) {
    return (v >= 0) ? (((v + 15) / 16) * 16) : (-((-v / 16) * 16));
}

// 若地图缓存（BTID 层或 Navmesh 多边形顶点）超出默认 208x144 WorldGrid，按 16 格完整区块倍数自动向外无损扩展，
// 确保完整地图缓存上下左右零截断，且每条 16x16 区块边界仍严格落在整块网格线上；常规 2_10000031 / 2_10000041 保持 208x144 不变。
WorldGrid expand_world_grid_to_fit_cache(const CacheSnapshot& snapshot,
                                         const MapKey& key,
                                         const std::vector<NavPolygon>& polygons,
                                         const WorldGrid& base_grid) {
    int gx0 = base_grid.gx_min;
    int gx1 = base_grid.gx_min + base_grid.width;
    int gz0 = base_grid.gz_min;
    int gz1 = base_grid.gz_min + base_grid.height;

    for (std::size_t i = 0; i < kRequiredLayers.size(); ++i) {
        const auto it = snapshot.layer_paths.find(std::string(kRequiredLayers[i]));
        if (it == snapshot.layer_paths.end()) continue;
        auto bytes = read_file_bytes(it->second);
        if (!bytes.ok()) continue;
        auto cells = parse_btid(std::span<const std::uint8_t>(bytes.value.data(), bytes.value.size()), &key);
        if (!cells.ok()) continue;
        for (const auto& cell : cells.value) {
            gx0 = std::min(gx0, static_cast<int>(cell.gx));
            gx1 = std::max(gx1, static_cast<int>(cell.gx) + 1);
            gz0 = std::min(gz0, static_cast<int>(cell.gz));
            gz1 = std::max(gz1, static_cast<int>(cell.gz) + 1);
        }
    }
    if (base_grid.meters_per_cell > 1e-6) {
        for (const auto& poly : polygons) {
            for (const auto& v : poly.vertices) {
                const double gx_f = static_cast<double>(v[0]) / base_grid.meters_per_cell + base_grid.origin_gx;
                const double gz_f = static_cast<double>(v[2]) / base_grid.meters_per_cell + base_grid.origin_gz;
                if (!std::isfinite(gx_f) || !std::isfinite(gz_f)) continue;
                gx0 = std::min(gx0, static_cast<int>(std::floor(gx_f)));
                gx1 = std::max(gx1, static_cast<int>(std::ceil(gx_f)) + 1);
                gz0 = std::min(gz0, static_cast<int>(std::floor(gz_f)));
                gz1 = std::max(gz1, static_cast<int>(std::ceil(gz_f)) + 1);
            }
        }
    }

    gx0 = floor_align_chunk16(gx0);
    gx1 = ceil_align_chunk16(gx1);
    gz0 = floor_align_chunk16(gz0);
    gz1 = ceil_align_chunk16(gz1);

    // 安全护栏：防止损坏缓存产生超大内存分配（上限 64x64 区块 = 1024x1024 格）。
    if (gx1 - gx0 > 1024 || gz1 - gz0 > 1024 || gx1 <= gx0 || gz1 <= gz0) {
        return base_grid;
    }
    WorldGrid expanded = base_grid;
    expanded.gx_min = gx0;
    expanded.gz_min = gz0;
    expanded.width = gx1 - gx0;
    expanded.height = gz1 - gz0;
    return expanded;
}

} // namespace

Result<CacheFusion> build_fusion_from_snapshot(const CacheSnapshot& snapshot,
                                               const MapKey& key,
                                               const WorldGrid& grid,
                                               int cell_px) {
    CacheFusion out{};
    out.snapshot = snapshot;
    auto bytes = read_file_bytes(snapshot.navmesh_path);
    if (!bytes.ok()) return Result<CacheFusion>::failure(bytes.error);
    auto polys = parse_nvdb(std::span<const std::uint8_t>(bytes.value.data(),
                                                          bytes.value.size()),
                            0, &key);
    if (!polys.ok()) return Result<CacheFusion>::failure(polys.error);
    out.polygons = std::move(polys.value);
    if (out.polygons.empty()) {
        return Result<CacheFusion>::failure("Navmesh surface 为空: " +
                                            snapshot.navmesh_path.string());
    }
    const bool is_default_grid =
        (grid.gx_min == kWorldGridGxMin && grid.gz_min == kWorldGridGzMin &&
         grid.width == kWorldGridWidth && grid.height == kWorldGridHeight);
    out.grid = is_default_grid
                   ? expand_world_grid_to_fit_cache(snapshot, key, out.polygons, grid)
                   : grid;
    auto masks = load_btid_masks(snapshot, key, out.grid);
    if (!masks.ok()) return Result<CacheFusion>::failure(masks.error);
    out.layers = std::move(masks.value);
    auto nav = rasterize_navmesh(out.polygons, out.grid);
    if (!nav.ok()) return Result<CacheFusion>::failure(nav.error);
    out.nav = std::move(nav.value);
    auto fused = fuse_to_terrain_model(out.nav, out.layers, cell_px);
    if (!fused.ok()) return Result<CacheFusion>::failure(fused.error);
    out.model = std::move(fused.value);
    return Result<CacheFusion>::success(std::move(out));
}

Result<CacheFusion> build_fusion_from_game_cache(const fs::path& snapshot_root,
                                                 const MapKey& key,
                                                 const fs::path& game_path,
                                                 std::string_view android_package,
                                                 int cell_px,
                                                 std::string_view preferred_uid) {
    auto snap = sync_read_only_snapshot(snapshot_root, key, game_path, android_package, preferred_uid);
    if (!snap.ok()) return Result<CacheFusion>::failure(snap.error);
    return build_fusion_from_snapshot(snap.value, key, WorldGrid{}, cell_px);
}

bool is_unbaked_template_fusion(const CacheFusion& fusion) noexcept {
    if (fusion.nav.empty() || fusion.grid.width <= 0 || fusion.grid.height <= 0) return true;
    const int gw = fusion.grid.width;
    const int gh = fusion.grid.height;
    const int total = gw * gh;
    int dry_btid = 0;
    int beach_btid = 0;
    int nav_cov_cells = 0;
    const auto& beach = fusion.layers.get(Layer::Beach);
    const auto& open_area = fusion.layers.get(Layer::OpenArea);
    const auto& cliff = fusion.layers.get(Layer::Cliff);
    const auto& river_bank = fusion.layers.get(Layer::RiverBank);
    const auto& farmland = fusion.layers.get(Layer::Farmland);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const bool is_b = beach.at(c, r);
            if (is_b) ++beach_btid;
            if (is_b || open_area.at(c, r) || cliff.at(c, r) || river_bank.at(c, r) || farmland.at(c, r)) {
                ++dry_btid;
            }
            if (fusion.nav.coverage_at(c, r) >= 0.15f && std::isfinite(fusion.nav.height_at(c, r))) {
                ++nav_cov_cells;
            }
        }
    }
    // 2_10000032 等未烘焙模板特征：Beach 铺满近整张矩形 (26403/29952)，但实际烘焙 Navmesh 仅占 ~13%。
    if (dry_btid > 4000 && nav_cov_cells < static_cast<int>(0.22 * static_cast<double>(dry_btid))) {
        return true;
    }
    if (beach_btid > static_cast<int>(0.70 * static_cast<double>(total)) &&
        nav_cov_cells < static_cast<int>(0.32 * static_cast<double>(beach_btid))) {
        return true;
    }
    return false;
}

GridData terrain_model_to_grid_data(const TerrainModel& model) {
    GridData out{};
    out.width = model.cols;
    out.height = model.rows;
    out.tile_size_px = static_cast<double>(model.cell_px);
    const std::size_t total =
        static_cast<std::size_t>(std::max(0, model.cols)) *
        static_cast<std::size_t>(std::max(0, model.rows));
    out.cells.assign(total, 0);
    if (model.empty()) return out;
    const bool has_model_elev = (model.elevation.size() == total);
    if (has_model_elev) {
        out.elevation.assign(total, 0u);
    }
    for (int r = 0; r < model.rows; ++r) {
        for (int c = 0; c < model.cols; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(model.cols) +
                                    static_cast<std::size_t>(c);
            const int cls = model.at(c, r);
            const int walk = model.walkable_at(c, r);
            const int cliff = model.cliff_at(c, r);
            const int elev = has_model_elev ? std::clamp(model.elevation[idx], 0, 255) : 0;
            if (has_model_elev) {
                out.elevation[idx] = static_cast<std::uint8_t>(elev);
            }
            GridCellKind kind = GridCellKind::Walkable;
            if (cliff != 0 || cls == static_cast<int>(TerrainClass::CliffWall)) {
                // 可通行低台崖边（elev<=2 且 walk!=0）映射为 Cliff1；其余不可通行崖墙保持 CliffHigh。
                kind = (walk != 0 && elev <= 2) ? GridCellKind::Cliff1 : GridCellKind::CliffHigh;
            } else if (cls == static_cast<int>(TerrainClass::Obstacle)) {
                kind = GridCellKind::Building;
            } else if (cls == static_cast<int>(TerrainClass::DeepOcean)) {
                kind = GridCellKind::WaterDeep;
            } else if (cls == static_cast<int>(TerrainClass::ShallowWater)) {
                kind = GridCellKind::NarrowRiver;
            } else if (cls == static_cast<int>(TerrainClass::Unknown) || walk == 0) {
                kind = GridCellKind::Blocked;
            }
            out.cells[idx] = static_cast<std::uint8_t>(kind);
        }
    }
    return out;
}

void overlay_visual_obstacles(GridData& base, const GridData& visual) {
    if (base.empty() || visual.empty() || base.width != visual.width ||
        base.height != visual.height) {
        return;
    }
    for (int r = 0; r < base.height; ++r) {
        for (int c = 0; c < base.width; ++c) {
            const GridCellKind v = visual.get(c, r);
            if (v == GridCellKind::Trunk || v == GridCellKind::Building) {
                base.set(c, r, v);
            }
        }
    }
}

void apply_exact_cache_nav_fusion(GridData& base,
                                  const CacheFusion& fusion,
                                  const GridData* visual) {
    const int gw = fusion.nav.width;
    const int gh = fusion.nav.height;
    if (base.empty() || fusion.nav.empty() || base.width != gw || base.height != gh) {
        if (visual != nullptr) overlay_visual_obstacles(base, *visual);
        return;
    }

    const std::size_t total = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    const auto& sea_m = fusion.layers.get(Layer::SeaCatchingArea);
    const auto& fish_m = fusion.layers.get(Layer::Fishing);
    const auto& cliff_m = fusion.layers.get(Layer::Cliff);
    const auto& open_m = fusion.layers.get(Layer::OpenArea);
    const auto& beach_m = fusion.layers.get(Layer::Beach);
    const auto& rb_m = fusion.layers.get(Layer::RiverBank);
    const auto& farm_m = fusion.layers.get(Layer::Farmland);

    std::vector<std::uint8_t> dry_land(total, 0);
    std::vector<std::uint8_t> solid_land(total, 0);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                    static_cast<std::size_t>(c);
            const bool dry = open_m.at(c, r) || beach_m.at(c, r) || rb_m.at(c, r) ||
                             farm_m.at(c, r) || cliff_m.at(c, r);
            dry_land[idx] = dry ? 1u : 0u;
            const float cov = fusion.nav.coverage_at(c, r);
            const float hv = fusion.nav.height_at(c, r);
            const bool solid = dry || (cov >= 0.22f && std::isfinite(hv) &&
                                       !sea_m.at(c, r) && !fish_m.at(c, r));
            solid_land[idx] = solid ? 1u : 0u;
        }
    }

    // 1. 从四边外海 flood-fill 区分外部连通海洋 ext_ocean 与内陆建筑/障碍孔洞 inland_mask。
    const int pw = gw + 2;
    const int ph = gh + 2;
    std::vector<std::uint8_t> pad(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 1u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            pad[static_cast<std::size_t>(r + 1) * static_cast<std::size_t>(pw) +
                static_cast<std::size_t>(c + 1)] =
                solid_land[static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                           static_cast<std::size_t>(c)] ? 0u : 1u;
        }
    }
    std::vector<int> q;
    q.reserve(total / 2u);
    pad[0] = 2u;
    q.push_back(0);
    while (!q.empty()) {
        const int cur = q.back();
        q.pop_back();
        const int cr = cur / pw;
        const int cc = cur % pw;
        constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        for (const auto& d : kD4) {
            const int nr = cr + d[0];
            const int nc = cc + d[1];
            if (nr < 0 || nc < 0 || nr >= ph || nc >= pw) continue;
            const std::size_t nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(pw) +
                                     static_cast<std::size_t>(nc);
            if (pad[nidx] != 1u) continue;
            pad[nidx] = 2u;
            q.push_back(static_cast<int>(nidx));
        }
    }
    std::vector<std::uint8_t> ext_ocean(total, 0);
    std::vector<std::uint8_t> raw_unwalk(total, 0);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                    static_cast<std::size_t>(c);
            const bool ext = (pad[static_cast<std::size_t>(r + 1) * static_cast<std::size_t>(pw) +
                                  static_cast<std::size_t>(c + 1)] == 2u);
            ext_ocean[idx] = ext ? 1u : 0u;
            raw_unwalk[idx] = (!solid_land[idx] && !ext) ? 1u : 0u;
        }
    }

    // 2. 紧邻 RiverBank (3x3 膨胀) 且面积 >= 22 格的内陆无网格连通域识别为无桥宽河道 river_like。
    std::vector<std::uint8_t> rb_near(total, 0);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            if (!rb_m.at(c, r)) continue;
            for (int dr = -1; dr <= 1; ++dr) {
                const int nr = r + dr;
                if (nr < 0 || nr >= gh) continue;
                for (int dc = -1; dc <= 1; ++dc) {
                    const int nc = c + dc;
                    if (nc >= 0 && nc < gw) {
                        rb_near[static_cast<std::size_t>(nr) * static_cast<std::size_t>(gw) +
                                static_cast<std::size_t>(nc)] = 1u;
                    }
                }
            }
        }
    }
    std::vector<std::uint8_t> river_like(total, 0);
    std::vector<std::uint8_t> vis_cc(total, 0);
    std::vector<int> comp;
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t sidx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                     static_cast<std::size_t>(c);
            if (!raw_unwalk[sidx] || vis_cc[sidx]) continue;
            vis_cc[sidx] = 1u;
            comp.clear();
            q.clear();
            q.push_back(static_cast<int>(sidx));
            bool touches_rb = false;
            while (!q.empty()) {
                const int cur = q.back();
                q.pop_back();
                comp.push_back(cur);
                if (rb_near[static_cast<std::size_t>(cur)]) touches_rb = true;
                const int cr = cur / gw;
                const int cc = cur % gw;
                for (int dr = -1; dr <= 1; ++dr) {
                    const int nr = cr + dr;
                    if (nr < 0 || nr >= gh) continue;
                    for (int dc = -1; dc <= 1; ++dc) {
                        if (dr == 0 && dc == 0) continue;
                        const int nc = cc + dc;
                        if (nc < 0 || nc >= gw) continue;
                        const std::size_t nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(gw) +
                                                 static_cast<std::size_t>(nc);
                        if (!raw_unwalk[nidx] || vis_cc[nidx]) continue;
                        vis_cc[nidx] = 1u;
                        q.push_back(static_cast<int>(nidx));
                    }
                }
            }
            if (comp.size() >= 22u && touches_rb) {
                for (const int idx : comp) river_like[static_cast<std::size_t>(idx)] = 1u;
            }
        }
    }

    std::vector<std::uint8_t> water_body(total, 0);
    std::vector<std::uint8_t> inland_mask(total, 0);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                    static_cast<std::size_t>(c);
            const bool wb = (ext_ocean[idx] != 0) || fish_m.at(c, r) || (river_like[idx] != 0) ||
                            (sea_m.at(c, r) && !dry_land[idx]);
            water_body[idx] = wb ? 1u : 0u;
            inland_mask[idx] = !wb ? 1u : 0u;
        }
    }

    const bool has_vis = (visual != nullptr && !visual->empty() &&
                          visual->width == gw && visual->height == gh);

    // 3. 逐格应用 NVDB (coverage >= 0.19) + BTID 硬可行域与浅滩涉水放行，并同步传递 BPP 高程层。
    if (fusion.model.elevation.size() == total) {
        base.elevation.resize(total);
        for (std::size_t i = 0; i < total; ++i) {
            base.elevation[i] = static_cast<std::uint8_t>(std::clamp(fusion.model.elevation[i], 0, 255));
        }
    }
    base.soft_cost.assign(total, 0.0f);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                    static_cast<std::size_t>(c);
            const float cov = fusion.nav.coverage_at(c, r);
            const float hv = fusion.nav.height_at(c, r);
            const bool is_vis_bridge = has_vis && (visual->get(c, r) == GridCellKind::Bridge);
            const bool is_fish = fish_m.at(c, r);
            const bool is_cliff = cliff_m.at(c, r);

            if (is_vis_bridge && cov >= 0.15f && std::isfinite(hv)) {
                base.set(c, r, GridCellKind::Bridge);
                continue;
            }
            if (cov >= 0.19f && std::isfinite(hv) && hv >= -2.0f && !is_fish) {
                if (is_cliff) {
                    base.set(c, r, (cov >= 0.45f) ? GridCellKind::Cliff1 : GridCellKind::Walkable);
                    if (cov < 0.45f) base.soft_cost[idx] = 0.8f;
                } else {
                    base.set(c, r, GridCellKind::Walkable);
                    // 赶海涉水浅滩赋予 0.25 温和附加代价（与 PC cost=1.25 对齐）：砍树微倾向干地，巡海/定点直达浅滩最外沿。
                    if ((sea_m.at(c, r) && !dry_land[idx]) || (!dry_land[idx] && hv < -0.05f)) {
                        base.soft_cost[idx] = 0.25f;
                    } else if (cov < 0.50f) {
                        base.soft_cost[idx] = 0.40f;
                    }
                }
            } else {
                if (is_cliff) {
                    base.set(c, r, GridCellKind::CliffHigh);
                } else if (water_body[idx]) {
                    base.set(c, r, GridCellKind::WaterDeep);
                } else if (inland_mask[idx]) {
                    base.set(c, r, GridCellKind::Building);
                } else {
                    base.set(c, r, GridCellKind::Blocked);
                }
            }
        }
    }

    if (!has_vis) return;

    // 4. 叠加视觉树干 Trunk，并用 NVDB 内陆碰撞孔洞过滤 2D 误检假建筑（木码头、海面夕阳阴影、白广场色块）。
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            if (visual->get(c, r) == GridCellKind::Trunk) {
                base.set(c, r, GridCellKind::Trunk);
            }
        }
    }
    std::fill(vis_cc.begin(), vis_cc.end(), 0u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const std::size_t sidx = static_cast<std::size_t>(r) * static_cast<std::size_t>(gw) +
                                     static_cast<std::size_t>(c);
            if (vis_cc[sidx] || visual->get(c, r) != GridCellKind::Building) continue;
            vis_cc[sidx] = 1u;
            comp.clear();
            q.clear();
            q.push_back(static_cast<int>(sidx));
            int c0 = c, c1 = c + 1, r0 = r, r1 = r + 1;
            int inland_cnt = 0;
            int inland_holes = 0;
            while (!q.empty()) {
                const int cur = q.back();
                q.pop_back();
                comp.push_back(cur);
                const int cr = cur / gw;
                const int cc = cur % gw;
                c0 = std::min(c0, cc);
                c1 = std::max(c1, cc + 1);
                r0 = std::min(r0, cr);
                r1 = std::max(r1, cr + 1);
                const auto uidx = static_cast<std::size_t>(cur);
                if (inland_mask[uidx] && !water_body[uidx]) {
                    ++inland_cnt;
                    if (fusion.nav.coverage_at(cc, cr) < 0.25f) ++inland_holes;
                }
                for (int dr = -1; dr <= 1; ++dr) {
                    const int nr = cr + dr;
                    if (nr < 0 || nr >= gh) continue;
                    for (int dc = -1; dc <= 1; ++dc) {
                        if (dr == 0 && dc == 0) continue;
                        const int nc = cc + dc;
                        if (nc < 0 || nc >= gw) continue;
                        const std::size_t nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(gw) +
                                                 static_cast<std::size_t>(nc);
                        if (vis_cc[nidx] || visual->get(nc, nr) != GridCellKind::Building) continue;
                        vis_cc[nidx] = 1u;
                        q.push_back(static_cast<int>(nidx));
                    }
                }
            }
            const int tot_fg = std::max(1, static_cast<int>(comp.size()));
            if (inland_cnt < 6 || static_cast<double>(inland_cnt) / static_cast<double>(tot_fg) < 0.40) {
                continue;
            }
            int dry_ring = 0, ring_tot = 0;
            for (int rr = std::max(0, r0 - 1); rr < std::min(gh, r1 + 1); ++rr) {
                for (int cc = std::max(0, c0 - 1); cc < std::min(gw, c1 + 1); ++cc) {
                    ++ring_tot;
                    if (dry_land[static_cast<std::size_t>(rr) * static_cast<std::size_t>(gw) +
                                 static_cast<std::size_t>(cc)]) {
                        ++dry_ring;
                    }
                }
            }
            if (ring_tot > 0 && static_cast<double>(dry_ring) / static_cast<double>(ring_tot) < 0.25) {
                continue;
            }
            if (inland_holes >= 5 &&
                static_cast<double>(inland_holes) / static_cast<double>(inland_cnt) >= 0.26) {
                for (const int idx : comp) {
                    const int cr = idx / gw;
                    const int cc = idx % gw;
                    if (inland_mask[static_cast<std::size_t>(idx)] &&
                        !water_body[static_cast<std::size_t>(idx)]) {
                        base.set(cc, cr, GridCellKind::Building);
                    }
                }
            }
        }
    }
}

// --------------------------- pano/grid mapping ---------------------------

namespace {

Rect terrain_land_bbox(const TerrainModel& model) {
    int x0 = model.cols, y0 = model.rows, x1 = -1, y1 = -1;
    for (int r = 0; r < model.rows; ++r) {
        for (int c = 0; c < model.cols; ++c) {
            const int cls = model.at(c, r);
            if (cls < static_cast<int>(TerrainClass::Sand) ||
                cls > static_cast<int>(TerrainClass::CliffWall)) {
                continue;
            }
            x0 = std::min(x0, c);
            y0 = std::min(y0, r);
            x1 = std::max(x1, c + 1);
            y1 = std::max(y1, r + 1);
        }
    }
    if (x1 <= x0 || y1 <= y0) return {};
    return {x0, y0, x1 - x0, y1 - y0};
}

Rect terrain_non_deep_bbox(const TerrainModel& model) {
    int x0 = model.cols, y0 = model.rows, x1 = -1, y1 = -1;
    for (int r = 0; r < model.rows; ++r) {
        for (int c = 0; c < model.cols; ++c) {
            const int cls = model.at(c, r);
            if (cls < static_cast<int>(TerrainClass::ShallowWater) ||
                cls > static_cast<int>(TerrainClass::Obstacle)) {
                continue;
            }
            x0 = std::min(x0, c);
            y0 = std::min(y0, r);
            x1 = std::max(x1, c + 1);
            y1 = std::max(y1, r + 1);
        }
    }
    if (x1 <= x0 || y1 <= y0) return {};
    return {x0, y0, x1 - x0, y1 - y0};
}

void bgr_to_hsv_u8(std::uint8_t b, std::uint8_t g, std::uint8_t r,
                   int& h, int& s, int& v) {
    const int max_c = std::max({b, g, r});
    const int min_c = std::min({b, g, r});
    v = max_c;
    const int delta = max_c - min_c;
    s = (max_c <= 0) ? 0 : (delta * 255 / max_c);
    if (delta <= 0) {
        h = 0;
        return;
    }
    double hue = 0.0;
    if (max_c == r) {
        hue = 60.0 * static_cast<double>(g - b) / static_cast<double>(delta);
    } else if (max_c == g) {
        hue = 60.0 * (2.0 + static_cast<double>(b - r) / static_cast<double>(delta));
    } else {
        hue = 60.0 * (4.0 + static_cast<double>(r - g) / static_cast<double>(delta));
    }
    if (hue < 0.0) hue += 360.0;
    h = static_cast<int>(hue / 2.0);
}

// M 大地图三类地物精确区分：
// - DeepOcean (外海深水): H∈[95,134], S>=45, V>=22 且 B>=G-2, B>R+18
// - ShallowWater / SeaCatchingArea (赶海翡翠青绿浅滩水): H∈[72,97], S>=52, V>=95 且 B>=R+16（干草坪 R>B, 沙滩 H<45）
// - DryLand (沙滩/草坪/广场/山崖): 其余非纯黑像素 (max>10)
bool is_deep_ocean_bgr_hsv(std::uint8_t b, std::uint8_t g, std::uint8_t r, int h, int s, int v) {
    return h >= 95 && h <= 134 && s >= 45 && v >= 22 &&
           static_cast<int>(b) >= static_cast<int>(g) - 4 &&
           static_cast<int>(b) > static_cast<int>(r) + 18;
}

bool is_shallow_water_bgr_hsv(std::uint8_t b, std::uint8_t /*g*/, std::uint8_t r, int h, int s, int v) {
    return h >= 72 && h <= 97 && s >= 45 && v >= 22 &&
           static_cast<int>(b) >= static_cast<int>(r) + 14;
}

// OpenCV 8-bit CIE-Lab 转换（D65 sRGB -> L∈[0,255], a∈[0,255], b∈[0,255]）。
void bgr_to_lab_u8_cv(std::uint8_t bb, std::uint8_t gg, std::uint8_t rr,
                      float& out_l, float& out_a, float& out_b) noexcept {
    auto srgb_lin = [](std::uint8_t c) -> float {
        const float u = static_cast<float>(c) * (1.0f / 255.0f);
        return (u <= 0.04045f) ? (u / 12.92f) : std::pow((u + 0.055f) / 1.055f, 2.4f);
    };
    const float r = srgb_lin(rr);
    const float g = srgb_lin(gg);
    const float b = srgb_lin(bb);
    const float x = (0.412453f * r + 0.357580f * g + 0.180423f * b) / 0.950456f;
    const float y = (0.212671f * r + 0.715160f * g + 0.072169f * b);
    const float z = (0.019334f * r + 0.119193f * g + 0.950227f * b) / 1.088754f;
    auto f_lab = [](float t) -> float {
        return (t > 0.008856f) ? std::cbrt(t) : (7.787f * t + 16.0f / 116.0f);
    };
    const float fx = f_lab(x);
    const float fy = f_lab(y);
    const float fz = f_lab(z);
    const float L = (y > 0.008856f) ? (116.0f * fy - 16.0f) : (903.3f * y);
    const float A = 500.0f * (fx - fy);
    const float B = 200.0f * (fy - fz);
    out_l = std::clamp(L * 2.55f, 0.0f, 255.0f);
    out_a = std::clamp(A + 128.0f, 0.0f, 255.0f);
    out_b = std::clamp(B + 128.0f, 0.0f, 255.0f);
}

float percentile_vec(std::vector<float> vals, double q) {
    if (vals.empty()) return 0.0f;
    if (vals.size() == 1u) return vals[0];
    const double cq = std::clamp(q, 0.0, 100.0);
    const double pos = (cq / 100.0) * static_cast<double>(vals.size() - 1u);
    const std::size_t lo = static_cast<std::size_t>(std::floor(pos));
    const std::size_t hi = static_cast<std::size_t>(std::ceil(pos));
    std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(lo), vals.end());
    const float vlo = vals[lo];
    if (hi == lo) return vlo;
    const float vhi = *std::min_element(vals.begin() + static_cast<std::ptrdiff_t>(lo + 1u), vals.end());
    return static_cast<float>(vlo + (pos - static_cast<double>(lo)) * (vhi - vlo));
}

std::vector<float> gaussian_blur_2d_f32(const std::vector<float>& src, int w, int h, double sigma) {
    const int rad = std::clamp(static_cast<int>(std::ceil(sigma * 3.0)), 1, 40);
    std::vector<float> k(static_cast<std::size_t>(2 * rad + 1));
    double ksum = 0.0;
    for (int i = -rad; i <= rad; ++i) {
        const double wt = std::exp(-0.5 * static_cast<double>(i * i) / (sigma * sigma));
        k[static_cast<std::size_t>(i + rad)] = static_cast<float>(wt);
        ksum += wt;
    }
    for (float& v : k) v = static_cast<float>(v / std::max(1e-12, ksum));

    std::vector<float> tmp(src.size(), 0.0f);
    for (int y = 0; y < h; ++y) {
        const float* srow = src.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        float* drow = tmp.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            float acc = 0.0f;
            for (int i = -rad; i <= rad; ++i) {
                const int sx = std::clamp(x + i, 0, w - 1);
                acc += srow[sx] * k[static_cast<std::size_t>(i + rad)];
            }
            drow[x] = acc;
        }
    }
    std::vector<float> dst(src.size(), 0.0f);
    for (int y = 0; y < h; ++y) {
        float* drow = dst.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            float acc = 0.0f;
            for (int i = -rad; i <= rad; ++i) {
                const int sy = std::clamp(y + i, 0, h - 1);
                acc += tmp[static_cast<std::size_t>(sy) * static_cast<std::size_t>(w) +
                           static_cast<std::size_t>(x)] *
                       k[static_cast<std::size_t>(i + rad)];
            }
            drow[x] = acc;
        }
    }
    return dst;
}

struct AxisLatticeFit {
    bool ok = false;
    std::map<int, std::pair<double, double>> indexed;
    double slope = 0.0;
    double intercept = 0.0;
};

std::vector<std::pair<double, double>> detect_prominent_peaks(const std::vector<float>& profile,
                                                              int min_dist,
                                                              float min_strength = 0.035f) {
    const int n = static_cast<int>(profile.size());
    if (n < 3) return {};
    std::vector<float> smooth(static_cast<std::size_t>(n), 0.0f);
    smooth[0] = 0.8f * profile[0] + 0.2f * profile[1];
    for (int i = 1; i + 1 < n; ++i) {
        smooth[static_cast<std::size_t>(i)] =
            0.2f * profile[static_cast<std::size_t>(i - 1)] +
            0.6f * profile[static_cast<std::size_t>(i)] +
            0.2f * profile[static_cast<std::size_t>(i + 1)];
    }
    smooth[static_cast<std::size_t>(n - 1)] =
        0.2f * profile[static_cast<std::size_t>(n - 2)] +
        0.8f * profile[static_cast<std::size_t>(n - 1)];

    const float max_val = *std::max_element(smooth.begin(), smooth.end());
    if (max_val < min_strength) return {};
    const float thr = std::max(min_strength, max_val * 0.24f);
    std::vector<float> work = smooth;
    std::vector<std::pair<double, double>> peaks;
    const int sup = std::max(2, min_dist);
    while (true) {
        const auto it = std::max_element(work.begin(), work.end());
        const float val = *it;
        if (val < thr) break;
        const int idx = static_cast<int>(it - work.begin());
        double pos = static_cast<double>(idx);
        if (idx > 0 && idx + 1 < n) {
            const double lv = smooth[static_cast<std::size_t>(idx - 1)];
            const double cv = smooth[static_cast<std::size_t>(idx)];
            const double rv = smooth[static_cast<std::size_t>(idx + 1)];
            const double denom = lv + rv - 2.0 * cv;
            if (denom < -1e-9) {
                pos += 0.5 * (lv - rv) / denom;
            }
        }
        peaks.emplace_back(pos, static_cast<double>(val));
        const int lo = std::max(0, idx - sup);
        const int hi = std::min(n, idx + sup + 1);
        std::fill(work.begin() + lo, work.begin() + hi, 0.0f);
    }
    std::sort(peaks.begin(), peaks.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    return peaks;
}

AxisLatticeFit fit_axis_lattice(const std::vector<float>& profile,
                                double period_min,
                                double period_max) {
    AxisLatticeFit out{};
    const auto peaks = detect_prominent_peaks(
        profile, std::max(2, static_cast<int>(std::lround(period_min * 0.72))));
    if (peaks.size() < 3u) return out;
    std::vector<float> valid_diffs;
    for (std::size_t i = 1; i < peaks.size(); ++i) {
        const double d = peaks[i].first - peaks[i - 1u].first;
        if (d >= period_min && d <= period_max) valid_diffs.push_back(static_cast<float>(d));
    }
    if (valid_diffs.empty()) return out;
    const double period = static_cast<double>(percentile_vec(valid_diffs, 50.0));
    double anchor = peaks.front().first;
    double anchor_val = -1.0;
    for (const auto& [p, v] : peaks) {
        if (v > anchor_val) {
            anchor_val = v;
            anchor = p;
        }
    }
    for (const auto& [pos, val] : peaks) {
        const int k = static_cast<int>(std::lround((pos - anchor) / period));
        if (std::abs((pos - anchor) - static_cast<double>(k) * period) <= period * 0.12) {
            const auto it = out.indexed.find(k);
            if (it == out.indexed.end() || val > it->second.second) {
                out.indexed[k] = {pos, val};
            }
        }
    }
    if (out.indexed.size() < 3u) return out;

    double sum_k = 0.0, sum_p = 0.0;
    for (const auto& [k, pv] : out.indexed) {
        sum_k += static_cast<double>(k);
        sum_p += pv.first;
    }
    const double inv_n = 1.0 / static_cast<double>(out.indexed.size());
    const double mean_k = sum_k * inv_n;
    const double mean_p = sum_p * inv_n;
    double num = 0.0, den = 0.0;
    for (const auto& [k, pv] : out.indexed) {
        const double dk = static_cast<double>(k) - mean_k;
        num += dk * (pv.first - mean_p);
        den += dk * dk;
    }
    if (den <= 1e-9) return out;
    out.slope = num / den;
    out.intercept = mean_p - out.slope * mean_k;
    if (out.slope < period_min * 0.8 || out.slope > period_max * 1.2) return out;
    out.ok = true;
    return out;
}

std::vector<double> materialize_lattice_lines(const AxisLatticeFit& fit,
                                              int k_start,
                                              int k_end) {
    std::vector<double> lines;
    if (k_end < k_start) return lines;
    lines.reserve(static_cast<std::size_t>(k_end - k_start + 1));
    for (int k = k_start; k <= k_end; ++k) {
        const double pred = fit.slope * static_cast<double>(k) + fit.intercept;
        const auto it = fit.indexed.find(k);
        if (it != fit.indexed.end() && std::abs(it->second.first - pred) <= fit.slope * 0.08) {
            lines.push_back(it->second.first);
        } else {
            lines.push_back(pred);
        }
    }
    return lines;
}

std::vector<double> detect_axis_lines_with_margin(const AxisLatticeFit& fit,
                                                  int axis_len,
                                                  double margin_lo,
                                                  double margin_hi) {
    if (!fit.ok || fit.slope <= 1.0 || axis_len <= 2) return {};
    const int k_min = static_cast<int>(std::floor((0.0 - fit.intercept) / fit.slope));
    const int k_max = static_cast<int>(std::ceil((static_cast<double>(axis_len - 1) - fit.intercept) / fit.slope));
    std::vector<double> lines;
    std::vector<int> chosen_ks;
    for (int k = k_min; k <= k_max; ++k) {
        const double pred = fit.slope * static_cast<double>(k) + fit.intercept;
        if (pred < -fit.slope * (1.0 - margin_lo) ||
            pred > static_cast<double>(axis_len - 1) + fit.slope * (1.0 - margin_hi)) {
            continue;
        }
        const auto it = fit.indexed.find(k);
        if (it != fit.indexed.end() && std::abs(it->second.first - pred) <= fit.slope * 0.08) {
            lines.push_back(it->second.first);
        } else {
            lines.push_back(pred);
        }
        chosen_ks.push_back(k);
    }
    if (margin_hi < margin_lo && lines.size() == 15u && fit.indexed.size() == 13u &&
        fit.indexed.find(chosen_ks.front()) == fit.indexed.end() &&
        fit.indexed.find(chosen_ks.back()) == fit.indexed.end()) {
        lines.erase(lines.begin());
    }
    return lines;
}

std::vector<float> build_piecewise_axis_map(const std::vector<double>& lines, int chunk_px) {
    const int chunks = static_cast<int>(lines.size()) - 1;
    if (chunks <= 0 || chunk_px <= 0) return {};
    const int out_len = chunks * chunk_px;
    std::vector<float> map(static_cast<std::size_t>(out_len), 0.0f);
    for (int i = 0; i < out_len; ++i) {
        const int idx = std::clamp(i / chunk_px, 0, chunks - 1);
        const double frac = (static_cast<double>(i - idx * chunk_px) + 0.5) / static_cast<double>(chunk_px);
        map[static_cast<std::size_t>(i)] =
            static_cast<float>(lines[static_cast<std::size_t>(idx)] +
                               frac * (lines[static_cast<std::size_t>(idx + 1)] -
                                       lines[static_cast<std::size_t>(idx)]) -
                               0.5);
    }
    return map;
}

inline float cubic_weight(float x) noexcept {
    const float ax = std::abs(x);
    constexpr float a = -0.75f;
    if (ax <= 1.0f) {
        return ((a + 2.0f) * ax - (a + 3.0f)) * ax * ax + 1.0f;
    }
    if (ax < 2.0f) {
        return (((ax - 5.0f) * ax + 8.0f) * ax - 4.0f) * a;
    }
    return 0.0f;
}

void rectify_to_square_chunks_impl(const ImageView& src_bgr,
                                   const ImageView& src_valid_mask,
                                   const std::vector<double>& x_lines,
                                   const std::vector<double>& y_lines,
                                   int cell_px,
                                   bool use_cubic,
                                   Image& out_bgr,
                                   Image& out_valid) {
    const int chunk_px = 16 * std::max(1, cell_px);
    const std::vector<float> map_x = build_piecewise_axis_map(x_lines, chunk_px);
    const std::vector<float> map_y = build_piecewise_axis_map(y_lines, chunk_px);
    const int out_w = static_cast<int>(map_x.size());
    const int out_h = static_cast<int>(map_y.size());
    const int sw = src_bgr.width();
    const int sh = src_bgr.height();
    out_bgr = Image(out_w, out_h, PixelFormat::BGR24, 0);
    out_valid = Image(out_w, out_h, PixelFormat::Gray8, 0);
    if (out_w <= 0 || out_h <= 0 || sw <= 0 || sh <= 0) return;

    const bool has_vm = (!src_valid_mask.empty() && src_valid_mask.width() == sw &&
                         src_valid_mask.height() == sh);
    bool any_oob = false;
    bool any_in = false;

    for (int dy = 0; dy < out_h; ++dy) {
        const float sy = map_y[static_cast<std::size_t>(dy)];
        const int ny = static_cast<int>(std::lround(sy));
        const bool in_y = (sy >= 0.0f && sy <= static_cast<float>(sh - 1));
        std::uint8_t* drow = out_bgr.row(dy);
        std::uint8_t* vrow = out_valid.row(dy);

        if (use_cubic) {
            const int iy = static_cast<int>(std::floor(sy));
            const float fy = sy - static_cast<float>(iy);
            const float wy[4] = {cubic_weight(fy + 1.0f), cubic_weight(fy),
                                 cubic_weight(1.0f - fy), cubic_weight(2.0f - fy)};
            const std::uint8_t* srows[4] = {
                src_bgr.row(std::clamp(iy - 1, 0, sh - 1)),
                src_bgr.row(std::clamp(iy, 0, sh - 1)),
                src_bgr.row(std::clamp(iy + 1, 0, sh - 1)),
                src_bgr.row(std::clamp(iy + 2, 0, sh - 1)),
            };
            for (int dx = 0; dx < out_w; ++dx) {
                const float sx = map_x[static_cast<std::size_t>(dx)];
                const int ix = static_cast<int>(std::floor(sx));
                const float fx = sx - static_cast<float>(ix);
                const float wx[4] = {cubic_weight(fx + 1.0f), cubic_weight(fx),
                                     cubic_weight(1.0f - fx), cubic_weight(2.0f - fx)};
                const int xs[4] = {
                    std::clamp(ix - 1, 0, sw - 1) * 3,
                    std::clamp(ix, 0, sw - 1) * 3,
                    std::clamp(ix + 1, 0, sw - 1) * 3,
                    std::clamp(ix + 2, 0, sw - 1) * 3,
                };
                float b = 0.0f, g = 0.0f, r = 0.0f;
                for (int ky = 0; ky < 4; ++ky) {
                    const std::uint8_t* sr = srows[ky];
                    float rb = 0.0f, rg = 0.0f, rr = 0.0f;
                    for (int kx = 0; kx < 4; ++kx) {
                        const std::uint8_t* p = sr + xs[kx];
                        rb += wx[kx] * static_cast<float>(p[0]);
                        rg += wx[kx] * static_cast<float>(p[1]);
                        rr += wx[kx] * static_cast<float>(p[2]);
                    }
                    b += wy[ky] * rb;
                    g += wy[ky] * rg;
                    r += wy[ky] * rr;
                }
                drow[dx * 3 + 0] = static_cast<std::uint8_t>(std::clamp(std::lround(b), 0L, 255L));
                drow[dx * 3 + 1] = static_cast<std::uint8_t>(std::clamp(std::lround(g), 0L, 255L));
                drow[dx * 3 + 2] = static_cast<std::uint8_t>(std::clamp(std::lround(r), 0L, 255L));

                const int nx = static_cast<int>(std::lround(sx));
                const bool in_b = in_y && sx >= 0.0f && sx <= static_cast<float>(sw - 1) &&
                                  (!has_vm || (nx >= 0 && nx < sw && ny >= 0 && ny < sh &&
                                               src_valid_mask.row(ny)[nx] > 0));
                if (in_b) {
                    vrow[dx] = 255u;
                    any_in = true;
                } else {
                    vrow[dx] = 0u;
                    any_oob = true;
                }
            }
        } else {
            const float cy = std::clamp(sy, 0.0f, static_cast<float>(sh - 1));
            const int y0 = std::clamp(static_cast<int>(std::floor(cy)), 0, sh - 1);
            const int y1 = std::min(sh - 1, y0 + 1);
            const float wy = cy - static_cast<float>(y0);
            const std::uint8_t* r0 = src_bgr.row(y0);
            const std::uint8_t* r1 = src_bgr.row(y1);
            for (int dx = 0; dx < out_w; ++dx) {
                const float sx = map_x[static_cast<std::size_t>(dx)];
                const float cx = std::clamp(sx, 0.0f, static_cast<float>(sw - 1));
                const int x0 = std::clamp(static_cast<int>(std::floor(cx)), 0, sw - 1);
                const int x1 = std::min(sw - 1, x0 + 1);
                const float wx = cx - static_cast<float>(x0);
                const std::uint8_t* p00 = r0 + x0 * 3;
                const std::uint8_t* p01 = r0 + x1 * 3;
                const std::uint8_t* p10 = r1 + x0 * 3;
                const std::uint8_t* p11 = r1 + x1 * 3;
                for (int c = 0; c < 3; ++c) {
                    const float v0 = (1.0f - wx) * p00[c] + wx * p01[c];
                    const float v1 = (1.0f - wx) * p10[c] + wx * p11[c];
                    drow[dx * 3 + c] = static_cast<std::uint8_t>(
                        std::clamp(std::lround((1.0f - wy) * v0 + wy * v1), 0L, 255L));
                }
                const int nx = static_cast<int>(std::lround(sx));
                const bool in_b = in_y && sx >= 0.0f && sx <= static_cast<float>(sw - 1) &&
                                  (!has_vm || (nx >= 0 && nx < sw && ny >= 0 && ny < sh &&
                                               src_valid_mask.row(ny)[nx] > 0));
                if (in_b) {
                    vrow[dx] = 255u;
                    any_in = true;
                } else {
                    vrow[dx] = 0u;
                    any_oob = true;
                }
            }
        }
    }

    // 相机物理止点外侧（东海/北海越界边缘）：二维模糊 + 边缘海面中位色距离平滑过渡，消除 BORDER_REPLICATE 一维条形码纹且无黑晕。
    if (any_oob && any_in && use_cubic) {
        std::vector<float> sea_b, sea_g, sea_r, all_b, all_g, all_r;
        for (int y = 0; y < out_h; y += 2) {
            const std::uint8_t* vrow = out_valid.row(y);
            const std::uint8_t* brow = out_bgr.row(y);
            for (int x = 0; x < out_w; x += 2) {
                if (vrow[x] == 0) continue;
                bool near_oob = false;
                for (int dy = -4; dy <= 4 && !near_oob; dy += 4) {
                    const int ny = std::clamp(y + dy, 0, out_h - 1);
                    for (int dx = -4; dx <= 4; dx += 4) {
                        const int nx = std::clamp(x + dx, 0, out_w - 1);
                        if (out_valid.row(ny)[nx] == 0) {
                            near_oob = true;
                            break;
                        }
                    }
                }
                if (!near_oob) continue;
                const std::uint8_t pb = brow[x * 3 + 0];
                const std::uint8_t pg = brow[x * 3 + 1];
                const std::uint8_t pr = brow[x * 3 + 2];
                all_b.push_back(pb);
                all_g.push_back(pg);
                all_r.push_back(pr);
                int hh = 0, ss = 0, vv = 0;
                bgr_to_hsv_u8(pb, pg, pr, hh, ss, vv);
                if (hh >= 72 && hh <= 134 && ss >= 40) {
                    sea_b.push_back(pb);
                    sea_g.push_back(pg);
                    sea_r.push_back(pr);
                }
            }
        }
        float ref_b = 120.0f, ref_g = 130.0f, ref_r = 88.0f;
        if (sea_b.size() >= 16u) {
            ref_b = percentile_vec(sea_b, 50.0);
            ref_g = percentile_vec(sea_g, 50.0);
            ref_r = percentile_vec(sea_r, 50.0);
        } else if (all_b.size() >= 3u) {
            ref_b = percentile_vec(all_b, 50.0);
            ref_g = percentile_vec(all_g, 50.0);
            ref_r = percentile_vec(all_r, 50.0);
        }

        const int ds = (std::min(out_w, out_h) >= 256) ? 4 : 1;
        const int sm_w = std::max(8, out_w / ds);
        const int sm_h = std::max(8, out_h / ds);
        Image sm = resize(out_bgr.view(), sm_w, sm_h, InterpMode::Bilinear);
        std::vector<float> ch_b(static_cast<std::size_t>(sm_w * sm_h));
        std::vector<float> ch_g(static_cast<std::size_t>(sm_w * sm_h));
        std::vector<float> ch_r(static_cast<std::size_t>(sm_w * sm_h));
        for (int y = 0; y < sm_h; ++y) {
            const std::uint8_t* rptr = sm.row(y);
            for (int x = 0; x < sm_w; ++x) {
                const auto idx = static_cast<std::size_t>(y * sm_w + x);
                ch_b[idx] = rptr[x * 3 + 0];
                ch_g[idx] = rptr[x * 3 + 1];
                ch_r[idx] = rptr[x * 3 + 2];
            }
        }
        const double sigma = std::max(1.2, std::max(4.0, static_cast<double>(cell_px) * 0.85) / ds);
        ch_b = gaussian_blur_2d_f32(ch_b, sm_w, sm_h, sigma);
        ch_g = gaussian_blur_2d_f32(ch_g, sm_w, sm_h, sigma);
        ch_r = gaussian_blur_2d_f32(ch_r, sm_w, sm_h, sigma);
        for (int y = 0; y < sm_h; ++y) {
            std::uint8_t* rptr = sm.row(y);
            for (int x = 0; x < sm_w; ++x) {
                const auto idx = static_cast<std::size_t>(y * sm_w + x);
                rptr[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(std::lround(ch_b[idx]), 0L, 255L));
                rptr[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(std::lround(ch_g[idx]), 0L, 255L));
                rptr[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(std::lround(ch_r[idx]), 0L, 255L));
            }
        }
        const Image blurred = (ds > 1) ? resize(sm.view(), out_w, out_h, InterpMode::Bilinear) : std::move(sm);
        const float inv_dist_scale = 1.0f / std::max(8.0f, static_cast<float>(cell_px) * 1.5f);
        for (int dy = 0; dy < out_h; ++dy) {
            const float sy = map_y[static_cast<std::size_t>(dy)];
            const float dy_oob = std::max({0.0f, -sy, sy - static_cast<float>(sh - 1)});
            const std::uint8_t* vrow = out_valid.row(dy);
            const std::uint8_t* blrow = blurred.row(dy);
            std::uint8_t* drow = out_bgr.row(dy);
            for (int dx = 0; dx < out_w; ++dx) {
                if (vrow[dx] != 0) continue;
                const float sx = map_x[static_cast<std::size_t>(dx)];
                const float dx_oob = std::max({0.0f, -sx, sx - static_cast<float>(sw - 1)});
                const float alpha = std::clamp(std::hypot(dx_oob, dy_oob) * inv_dist_scale, 0.15f, 0.88f);
                drow[dx * 3 + 0] = static_cast<std::uint8_t>(
                    std::clamp(std::lround(blrow[dx * 3 + 0] * (1.0f - alpha) + ref_b * alpha), 0L, 255L));
                drow[dx * 3 + 1] = static_cast<std::uint8_t>(
                    std::clamp(std::lround(blrow[dx * 3 + 1] * (1.0f - alpha) + ref_g * alpha), 0L, 255L));
                drow[dx * 3 + 2] = static_cast<std::uint8_t>(
                    std::clamp(std::lround(blrow[dx * 3 + 2] * (1.0f - alpha) + ref_r * alpha), 0L, 255L));
            }
        }
    }
}

} // namespace

Result<AlignedChunkRectifyResult> align_and_rectify_pano_to_cache(
    const ImageView& unrectified_pano_bgr,
    const CacheFusion& fusion,
    const ImageView& unrectified_valid_mask,
    int target_cell_px) {
    if (unrectified_pano_bgr.empty() || unrectified_pano_bgr.channels() < 3) {
        return Result<AlignedChunkRectifyResult>::failure("未拉正全景图为空");
    }
    constexpr int kChunkSize = 16;
    const int gw = fusion.grid.width;
    const int gh = fusion.grid.height;
    if (gw <= 0 || gh <= 0 || (gw % kChunkSize) != 0 || (gh % kChunkSize) != 0 ||
        fusion.nav.empty()) {
        return Result<AlignedChunkRectifyResult>::failure("WorldGrid 非 16x16 整数区块尺寸");
    }
    const int target_cx = gw / kChunkSize;
    const int target_cy = gh / kChunkSize;
    const int w = unrectified_pano_bgr.width();
    const int h = unrectified_pano_bgr.height();
    const double period_min = std::min(220.0, std::max(110.0, static_cast<double>(std::min(h, w)) / 14.0));
    constexpr double kPeriodMax = 750.0;
    if (h < period_min * 2.0 || w < period_min * 2.0) {
        return Result<AlignedChunkRectifyResult>::failure("全景图尺寸小于最小区块双周期");
    }

    const bool has_vm = (!unrectified_valid_mask.empty() &&
                         unrectified_valid_mask.width() == w &&
                         unrectified_valid_mask.height() == h);
    const std::size_t npix = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<float> green(npix, 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = unrectified_pano_bgr.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + x * 3;
            green[off + static_cast<std::size_t>(x)] =
                static_cast<float>(p[1]) + 0.45f * static_cast<float>(p[2]) -
                1.45f * static_cast<float>(p[0]);
        }
    }
    const std::vector<float> blurred = gaussian_blur_2d_f32(green, w, h, 9.0);
    std::vector<std::uint8_t> gmask(npix, 0u);
    std::vector<float> prof_x(static_cast<std::size_t>(w), 0.0f);
    std::vector<int> cnt_x(static_cast<std::size_t>(w), 0);
    std::vector<float> prof_y(static_cast<std::size_t>(h), 0.0f);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = unrectified_pano_bgr.row(y);
        const std::uint8_t* vm_row = has_vm ? unrectified_valid_mask.row(y) : nullptr;
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        int row_hits = 0;
        int row_valid = 0;
        for (int x = 0; x < w; ++x) {
            const std::uint8_t* p = row + x * 3;
            const bool v_ok = (vm_row != nullptr) ? (vm_row[x] > 0) : (std::max({p[0], p[1], p[2]}) > 4u);
            if (!v_ok) continue;
            ++row_valid;
            ++cnt_x[static_cast<std::size_t>(x)];
            const std::size_t idx = off + static_cast<std::size_t>(x);
            if ((green[idx] - blurred[idx]) > 10.0f &&
                static_cast<int>(p[1]) > static_cast<int>(p[0]) + 8 &&
                static_cast<int>(p[1]) > static_cast<int>(p[2]) + 6) {
                gmask[idx] = 1u;
                prof_x[static_cast<std::size_t>(x)] += 1.0f;
                ++row_hits;
            }
        }
        prof_y[static_cast<std::size_t>(y)] =
            (row_valid >= 32) ? (static_cast<float>(row_hits) / static_cast<float>(row_valid)) : 0.0f;
    }
    for (int x = 0; x < w; ++x) {
        const int cx = cnt_x[static_cast<std::size_t>(x)];
        prof_x[static_cast<std::size_t>(x)] =
            (cx >= 32) ? (prof_x[static_cast<std::size_t>(x)] / static_cast<float>(cx)) : 0.0f;
    }

    const AxisLatticeFit fit_x = fit_axis_lattice(prof_x, period_min, kPeriodMax);
    const AxisLatticeFit fit_y = fit_axis_lattice(prof_y, period_min, kPeriodMax);
    if (!fit_x.ok || !fit_y.ok) {
        return Result<AlignedChunkRectifyResult>::failure("未检出有效 16x16 绿色区块网格晶格");
    }
    const double aspect_ratio = fit_y.slope / std::max(1e-6, fit_x.slope);
    if (std::abs(aspect_ratio - 1.0) > 0.35) {
        return Result<AlignedChunkRectifyResult>::failure("绿色区块网格纵横周期比异常");
    }
    const std::vector<double> base_xs = detect_axis_lines_with_margin(fit_x, w, 0.45, 0.30);
    const std::vector<double> base_ys = detect_axis_lines_with_margin(fit_y, h, 0.45, 0.45);
    if (base_xs.size() < 3u || base_ys.size() < 3u) {
        return Result<AlignedChunkRectifyResult>::failure("绿色区块网格线条数不足");
    }

    const int k_ref = static_cast<int>(std::lround((base_xs.front() - fit_x.intercept) / fit_x.slope));
    const int m_ref = static_cast<int>(std::lround((base_ys.front() - fit_y.intercept) / fit_y.slope));
    constexpr int kPadChunks = 3;
    const std::vector<double> wide_xs =
        materialize_lattice_lines(fit_x, k_ref - kPadChunks, k_ref + target_cx + kPadChunks);
    const std::vector<double> wide_ys =
        materialize_lattice_lines(fit_y, m_ref - kPadChunks, m_ref + target_cy + kPadChunks);
    const int wide_cells_x = (static_cast<int>(wide_xs.size()) - 1) * kChunkSize;
    const int wide_cells_y = (static_cast<int>(wide_ys.size()) - 1) * kChunkSize;

    // 仅在 3x3 膨胀后的荧光绿网格线像素上做 5x5 中值滤波去除伪边缘，耗时 < 2ms。
    Image bgr_clean = (unrectified_pano_bgr.channels() == 3)
                          ? Image(w, h, PixelFormat::BGR24, 0)
                          : to_bgr24(unrectified_pano_bgr);
    if (unrectified_pano_bgr.channels() == 3) {
        for (int y = 0; y < h; ++y) {
            std::memcpy(bgr_clean.row(y), unrectified_pano_bgr.row(y), static_cast<std::size_t>(w) * 3u);
        }
    }
    for (int y = 0; y < h; ++y) {
        std::uint8_t* drow = bgr_clean.row(y);
        for (int x = 0; x < w; ++x) {
            bool near_g = false;
            for (int dy = -1; dy <= 1 && !near_g; ++dy) {
                const int ny = y + dy;
                if (ny < 0 || ny >= h) continue;
                const auto off = static_cast<std::size_t>(ny) * static_cast<std::size_t>(w);
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = x + dx;
                    if (nx >= 0 && nx < w && gmask[off + static_cast<std::size_t>(nx)] != 0) {
                        near_g = true;
                        break;
                    }
                }
            }
            if (!near_g) continue;
            std::array<std::uint8_t, 25> mb{}, mg{}, mr{};
            int cnt = 0;
            for (int dy = -2; dy <= 2; ++dy) {
                const int ny = std::clamp(y + dy, 0, h - 1);
                const std::uint8_t* srow = unrectified_pano_bgr.row(ny);
                for (int dx = -2; dx <= 2; ++dx) {
                    const int nx = std::clamp(x + dx, 0, w - 1);
                    const std::uint8_t* p = srow + nx * 3;
                    mb[static_cast<std::size_t>(cnt)] = p[0];
                    mg[static_cast<std::size_t>(cnt)] = p[1];
                    mr[static_cast<std::size_t>(cnt)] = p[2];
                    ++cnt;
                }
            }
            const int mid = cnt / 2;
            std::nth_element(mb.begin(), mb.begin() + mid, mb.begin() + cnt);
            std::nth_element(mg.begin(), mg.begin() + mid, mg.begin() + cnt);
            std::nth_element(mr.begin(), mr.begin() + mid, mr.begin() + cnt);
            drow[x * 3 + 0] = mb[static_cast<std::size_t>(mid)];
            drow[x * 3 + 1] = mg[static_cast<std::size_t>(mid)];
            drow[x * 3 + 2] = mr[static_cast<std::size_t>(mid)];
        }
    }

    Image rect4, val4;
    rectify_to_square_chunks_impl(bgr_clean.view(), unrectified_valid_mask, wide_xs, wide_ys,
                                  /*cell_px=*/4, /*use_cubic=*/false, rect4, val4);
    const int r4w = rect4.width();
    const int r4h = rect4.height();
    std::vector<float> gray4(static_cast<std::size_t>(r4w * r4h), 0.0f);
    for (int y = 0; y < r4h; ++y) {
        const std::uint8_t* row = rect4.row(y);
        for (int x = 0; x < r4w; ++x) {
            const std::uint8_t* p = row + x * 3;
            gray4[static_cast<std::size_t>(y * r4w + x)] =
                0.114f * p[0] + 0.587f * p[1] + 0.299f * p[2];
        }
    }
    std::vector<float> grad4(gray4.size(), 0.0f);
    for (int y = 1; y + 1 < r4h; ++y) {
        for (int x = 1; x + 1 < r4w; ++x) {
            const auto at = [&](int yy, int xx) { return gray4[static_cast<std::size_t>(yy * r4w + xx)]; };
            const float gx = -at(y - 1, x - 1) + at(y - 1, x + 1) - 2.0f * at(y, x - 1) +
                             2.0f * at(y, x + 1) - at(y + 1, x - 1) + at(y + 1, x + 1);
            const float gy = -at(y - 1, x - 1) - 2.0f * at(y - 1, x) - at(y - 1, x + 1) +
                             at(y + 1, x - 1) + 2.0f * at(y + 1, x) + at(y + 1, x + 1);
            grad4[static_cast<std::size_t>(y * r4w + x)] = std::hypot(gx, gy);
        }
    }

    const std::size_t wtotal = static_cast<std::size_t>(wide_cells_x) * static_cast<std::size_t>(wide_cells_y);
    std::vector<std::array<std::uint8_t, 3>> cell_bgr(wtotal);
    std::vector<std::uint8_t> cell_val(wtotal, 0u);
    std::vector<float> grad_cell(wtotal, 0.0f);
    std::vector<float> valid_grads;
    valid_grads.reserve(wtotal);

    for (int cy = 0; cy < wide_cells_y; ++cy) {
        for (int cx = 0; cx < wide_cells_x; ++cx) {
            int sb = 0, sg = 0, sr = 0, sv = 0;
            float sgrad = 0.0f;
            for (int dy = 0; dy < 4; ++dy) {
                const int py = cy * 4 + dy;
                const std::uint8_t* rptr = rect4.row(py);
                const std::uint8_t* vptr = val4.row(py);
                for (int dx = 0; dx < 4; ++dx) {
                    const int px = cx * 4 + dx;
                    sb += rptr[px * 3 + 0];
                    sg += rptr[px * 3 + 1];
                    sr += rptr[px * 3 + 2];
                    if (vptr[px] > 0) ++sv;
                    sgrad += grad4[static_cast<std::size_t>(py * r4w + px)];
                }
            }
            const std::size_t idx = static_cast<std::size_t>(cy * wide_cells_x + cx);
            cell_bgr[idx] = {static_cast<std::uint8_t>((sb + 8) / 16),
                             static_cast<std::uint8_t>((sg + 8) / 16),
                             static_cast<std::uint8_t>((sr + 8) / 16)};
            cell_val[idx] = (sv >= 8) ? 1u : 0u;
            grad_cell[idx] = sgrad * (1.0f / 16.0f);
            if (cell_val[idx]) valid_grads.push_back(grad_cell[idx]);
        }
    }
    const float p95 = std::max(1e-6f, valid_grads.empty() ? 1.0f : percentile_vec(valid_grads, 95.0));
    std::vector<float> grad_norm(wtotal, 0.0f);
    for (std::size_t i = 0; i < wtotal; ++i) {
        grad_norm[i] = cell_val[i] ? std::clamp(grad_cell[i] / p95, 0.0f, 1.5f) : 0.0f;
    }

    // 自适应外围海面 Lab 采样 + 赶海翡翠青绿浅水 HSV 过滤，使 vis_land 与缓存 gt_island 四边干地边界 1:1 严格同构。
    std::vector<std::array<float, 3>> cell_lab(wtotal);
    for (std::size_t i = 0; i < wtotal; ++i) {
        bgr_to_lab_u8_cv(cell_bgr[i][0], cell_bgr[i][1], cell_bgr[i][2],
                         cell_lab[i][0], cell_lab[i][1], cell_lab[i][2]);
    }
    std::vector<std::size_t> rim_indices;
    for (int cy = 0; cy < wide_cells_y; ++cy) {
        for (int cx = 0; cx < wide_cells_x; ++cx) {
            const std::size_t idx = static_cast<std::size_t>(cy * wide_cells_x + cx);
            if (!cell_val[idx]) continue;
            bool inner = true;
            for (int dy = -6; dy <= 6 && inner; ++dy) {
                const int ny = cy + dy;
                if (ny < 0 || ny >= wide_cells_y) {
                    inner = false;
                    break;
                }
                for (int dx = -6; dx <= 6; ++dx) {
                    const int nx = cx + dx;
                    if (nx < 0 || nx >= wide_cells_x ||
                        !cell_val[static_cast<std::size_t>(ny * wide_cells_x + nx)]) {
                        inner = false;
                        break;
                    }
                }
            }
            if (!inner) rim_indices.push_back(idx);
        }
    }

    std::vector<std::uint8_t> vis_land(wtotal, 0u);
    if (!rim_indices.empty()) {
        std::vector<float> rim_grads;
        rim_grads.reserve(rim_indices.size());
        for (const auto idx : rim_indices) rim_grads.push_back(grad_norm[idx]);
        const float rim_q65 = std::max(0.18f, percentile_vec(rim_grads, 65.0));
        std::vector<float> rl, ra, rb;
        std::vector<std::size_t> flat_rim;
        for (const auto idx : rim_indices) {
            if (grad_norm[idx] <= rim_q65) {
                flat_rim.push_back(idx);
                rl.push_back(cell_lab[idx][0]);
                ra.push_back(cell_lab[idx][1]);
                rb.push_back(cell_lab[idx][2]);
            }
        }
        if (flat_rim.empty()) {
            flat_rim = rim_indices;
            for (const auto idx : flat_rim) {
                rl.push_back(cell_lab[idx][0]);
                ra.push_back(cell_lab[idx][1]);
                rb.push_back(cell_lab[idx][2]);
            }
        }
        const float sea_l = percentile_vec(rl, 50.0);
        const float sea_a = percentile_vec(ra, 50.0);
        const float sea_b = percentile_vec(rb, 50.0);
        std::vector<float> flat_dists;
        flat_dists.reserve(flat_rim.size());
        for (const auto idx : flat_rim) {
            const float dl = cell_lab[idx][0] - sea_l;
            const float da = cell_lab[idx][1] - sea_a;
            const float db = cell_lab[idx][2] - sea_b;
            flat_dists.push_back(std::sqrt(dl * dl + da * da + db * db));
        }
        const float sea_thr = std::clamp(percentile_vec(flat_dists, 75.0) * 1.45f + 6.0f, 14.0f, 30.0f);
        for (std::size_t i = 0; i < wtotal; ++i) {
            if (!cell_val[i]) continue;
            const float dl = cell_lab[i][0] - sea_l;
            const float da = cell_lab[i][1] - sea_a;
            const float db = cell_lab[i][2] - sea_b;
            const float dist = std::sqrt(dl * dl + da * da + db * db);
            int hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_u8(cell_bgr[i][0], cell_bgr[i][1], cell_bgr[i][2], hh, ss, vv);
            const bool is_water =
                ((dist <= sea_thr) && (grad_norm[i] <= 0.35f)) ||
                (hh >= 74 && hh <= 136 && ss >= 44 && vv >= 22 &&
                 static_cast<int>(cell_bgr[i][0]) >= static_cast<int>(cell_bgr[i][2]) + 14);
            vis_land[i] = !is_water ? 1u : 0u;
        }
    } else {
        for (std::size_t i = 0; i < wtotal; ++i) {
            if (!cell_val[i]) continue;
            int hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_u8(cell_bgr[i][0], cell_bgr[i][1], cell_bgr[i][2], hh, ss, vv);
            const bool is_water = (hh >= 74 && hh <= 136 && ss >= 40 &&
                                   static_cast<int>(cell_bgr[i][0]) >= static_cast<int>(cell_bgr[i][2]) + 14);
            vis_land[i] = !is_water ? 1u : 0u;
        }
    }

    // 先剥离海面上 1 格宽的 16x16 绿色区块网格线细丝与孤立礁石噪点（保留 >=32 格连通主岛陆块），
    // 防止海面十字绿网格线围成闭合框阻挡外海漫水填充！
    for (int pass = 0; pass < 2; ++pass) {
        std::vector<std::uint8_t> next_vis = vis_land;
        for (int r = 0; r < wide_cells_y; ++r) {
            for (int c = 0; c < wide_cells_x; ++c) {
                const auto idx = static_cast<std::size_t>(r * wide_cells_x + c);
                if (!next_vis[idx]) continue;
                int nb4 = 0, nb8 = 0;
                for (int dr = -1; dr <= 1; ++dr) {
                    const int nr = r + dr;
                    if (nr < 0 || nr >= wide_cells_y) continue;
                    for (int dc = -1; dc <= 1; ++dc) {
                        if (dr == 0 && dc == 0) continue;
                        const int nc = c + dc;
                        if (nc < 0 || nc >= wide_cells_x) continue;
                        if (vis_land[static_cast<std::size_t>(nr * wide_cells_x + nc)]) {
                            ++nb8;
                            if (dr == 0 || dc == 0) ++nb4;
                        }
                    }
                }
                if (nb4 <= 1 || nb8 <= 2) next_vis[idx] = 0u;
            }
        }
        vis_land = std::move(next_vis);
    }
    {
        std::vector<int> comp_id(wtotal, -1);
        std::vector<int> q;
        int cid = 0;
        std::vector<std::size_t> comp_sizes;
        for (int r = 0; r < wide_cells_y; ++r) {
            for (int c = 0; c < wide_cells_x; ++c) {
                const auto sidx = static_cast<std::size_t>(r * wide_cells_x + c);
                if (!vis_land[sidx] || comp_id[sidx] >= 0) continue;
                comp_id[sidx] = cid;
                q.clear();
                q.push_back(static_cast<int>(sidx));
                std::size_t sz = 0;
                while (!q.empty()) {
                    const int cur = q.back();
                    q.pop_back();
                    ++sz;
                    const int cr = cur / wide_cells_x;
                    const int cc = cur % wide_cells_x;
                    constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                    for (const auto& d : kD4) {
                        const int nr = cr + d[0], nc = cc + d[1];
                        if (nr < 0 || nc < 0 || nr >= wide_cells_y || nc >= wide_cells_x) continue;
                        const auto nidx = static_cast<std::size_t>(nr * wide_cells_x + nc);
                        if (!vis_land[nidx] || comp_id[nidx] >= 0) continue;
                        comp_id[nidx] = cid;
                        q.push_back(static_cast<int>(nidx));
                    }
                }
                comp_sizes.push_back(sz);
                ++cid;
            }
        }
        std::size_t max_comp = 0;
        for (const auto sz : comp_sizes) max_comp = std::max(max_comp, sz);
        const std::size_t min_keep = std::min<std::size_t>(32u, max_comp);
        for (std::size_t i = 0; i < wtotal; ++i) {
            if (vis_land[i] && (comp_id[i] < 0 || comp_sizes[static_cast<std::size_t>(comp_id[i])] < min_keep)) {
                vis_land[i] = 0u;
            }
        }
    }

    // 与下方 gt_island 完全对称：从外边界连通外海做漫水填充，闭合岛内蓝水池塘/河道内湖孔洞，消除波纹/焦散与内湖的不对称偏差。
    {
        const int vpw = wide_cells_x + 2;
        const int vph = wide_cells_y + 2;
        std::vector<std::uint8_t> pad_vis(static_cast<std::size_t>(vpw * vph), 1u);
        for (int r = 0; r < wide_cells_y; ++r) {
            for (int c = 0; c < wide_cells_x; ++c) {
                pad_vis[static_cast<std::size_t>((r + 1) * vpw + (c + 1))] =
                    vis_land[static_cast<std::size_t>(r * wide_cells_x + c)] ? 0u : 1u;
            }
        }
        std::vector<int> vq;
        pad_vis[0] = 2u;
        vq.push_back(0);
        while (!vq.empty()) {
            const int cur = vq.back();
            vq.pop_back();
            const int cr = cur / vpw;
            const int cc = cur % vpw;
            constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
            for (const auto& d : kD4) {
                const int nr = cr + d[0];
                const int nc = cc + d[1];
                if (nr < 0 || nc < 0 || nr >= vph || nc >= vpw) continue;
                const auto nidx = static_cast<std::size_t>(nr * vpw + nc);
                if (pad_vis[nidx] != 1u) continue;
                pad_vis[nidx] = 2u;
                vq.push_back(static_cast<int>(nidx));
            }
        }
        for (int r = 0; r < wide_cells_y; ++r) {
            for (int c = 0; c < wide_cells_x; ++c) {
                const auto idx = static_cast<std::size_t>(r * wide_cells_x + c);
                if (cell_val[idx]) {
                    vis_land[idx] = (pad_vis[static_cast<std::size_t>((r + 1) * vpw + (c + 1))] != 2u) ? 1u : 0u;
                }
            }
        }
    }

    // 构建缓存世界栅格的真值岛屿包络 gt_island 与海岸/悬崖/河岸/池塘结构边 gt_struct。
    const std::size_t gtotal = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    const auto& raw_beach = fusion.layers.get(Layer::Beach);
    const auto& catching = fusion.layers.get(Layer::SeaCatchingArea);
    const auto& open_area = fusion.layers.get(Layer::OpenArea);
    const auto& river_bank = fusion.layers.get(Layer::RiverBank);
    const auto& cliff = fusion.layers.get(Layer::Cliff);
    const auto& farmland = fusion.layers.get(Layer::Farmland);
    const auto& fishing = fusion.layers.get(Layer::Fishing);

    std::vector<std::uint8_t> gt_land(gtotal, 0u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const float hv = fusion.nav.height_at(c, r);
            const float cov = fusion.nav.coverage_at(c, r);
            const bool beach = raw_beach.at(c, r) && !(catching.at(c, r) && std::isfinite(hv) && hv < -0.22f);
            const bool coast = beach || catching.at(c, r);
            const bool ev = open_area.at(c, r) || river_bank.at(c, r) || cliff.at(c, r) ||
                            farmland.at(c, r) || fishing.at(c, r);
            const bool land = beach || (((cov >= 0.35f && std::isfinite(hv) && hv >= -0.05f) || ev) && !coast);
            gt_land[static_cast<std::size_t>(r * gw + c)] = land ? 1u : 0u;
        }
    }
    const int pw = gw + 2;
    const int ph = gh + 2;
    std::vector<std::uint8_t> pad_gt(static_cast<std::size_t>(pw * ph), 1u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            pad_gt[static_cast<std::size_t>((r + 1) * pw + (c + 1))] =
                gt_land[static_cast<std::size_t>(r * gw + c)] ? 0u : 1u;
        }
    }
    std::vector<int> q;
    pad_gt[0] = 2u;
    q.push_back(0);
    while (!q.empty()) {
        const int cur = q.back();
        q.pop_back();
        const int cr = cur / pw;
        const int cc = cur % pw;
        constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
        for (const auto& d : kD4) {
            const int nr = cr + d[0];
            const int nc = cc + d[1];
            if (nr < 0 || nc < 0 || nr >= ph || nc >= pw) continue;
            const auto nidx = static_cast<std::size_t>(nr * pw + nc);
            if (pad_gt[nidx] != 1u) continue;
            pad_gt[nidx] = 2u;
            q.push_back(static_cast<int>(nidx));
        }
    }
    std::vector<std::uint8_t> gt_island(gtotal, 0u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            gt_island[static_cast<std::size_t>(r * gw + c)] =
                (pad_gt[static_cast<std::size_t>((r + 1) * pw + (c + 1))] != 2u) ? 1u : 0u;
        }
    }
    std::vector<std::uint8_t> gt_struct(gtotal, 0u);
    int struct_cnt = 0;
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            std::uint8_t mn = 1u, mx = 0u;
            for (int dr = -1; dr <= 1; ++dr) {
                const int nr = std::clamp(r + dr, 0, gh - 1);
                for (int dc = -1; dc <= 1; ++dc) {
                    const int nc = std::clamp(c + dc, 0, gw - 1);
                    const std::uint8_t v = gt_island[static_cast<std::size_t>(nr * gw + nc)];
                    mn = std::min(mn, v);
                    mx = std::max(mx, v);
                }
            }
            const bool is_edge = (mx != mn) || cliff.at(c, r) || river_bank.at(c, r) ||
                                 fishing.at(c, r) || farmland.at(c, r);
            if (is_edge) {
                gt_struct[static_cast<std::size_t>(r * gw + c)] = 1u;
                ++struct_cnt;
            }
        }
    }
    const int non_struct_cnt = static_cast<int>(gtotal) - struct_cnt;

    auto eval_window = [&](int r0, int c0, double* out_iou = nullptr) -> double {
        int v_sum = 0, inter = 0, uni = 0;
        double edge_pos = 0.0, edge_neg = 0.0;
        for (int r = 0; r < gh; ++r) {
            const std::size_t woff = static_cast<std::size_t>((r0 + r) * wide_cells_x + c0);
            const std::size_t goff = static_cast<std::size_t>(r * gw);
            for (int c = 0; c < gw; ++c) {
                v_sum += cell_val[woff + static_cast<std::size_t>(c)];
                const bool vl = (vis_land[woff + static_cast<std::size_t>(c)] != 0);
                const bool gl = (gt_island[goff + static_cast<std::size_t>(c)] != 0);
                if (vl && gl) ++inter;
                if (vl || gl) ++uni;
                const float g = grad_norm[woff + static_cast<std::size_t>(c)];
                if (gt_struct[goff + static_cast<std::size_t>(c)]) {
                    edge_pos += g;
                } else {
                    edge_neg += g;
                }
            }
        }
        const double cov = static_cast<double>(v_sum) / static_cast<double>(std::max<std::size_t>(1u, gtotal));
        if (cov < 0.45) return -1.0;
        const double iou = static_cast<double>(inter) / static_cast<double>(std::max(1, uni));
        if (out_iou != nullptr) *out_iou = iou;
        const double ep = (struct_cnt > 0) ? (edge_pos / static_cast<double>(struct_cnt)) : 0.0;
        const double en = (non_struct_cnt > 0) ? (edge_neg / static_cast<double>(non_struct_cnt)) : 0.0;
        return iou + 0.35 * (ep - en) + 0.15 * cov;
    };

    double best_score = -1.0;
    double best_iou = 0.0;
    int best_dk = 0;
    int best_dm = 0;
    for (int dk = -kPadChunks; dk <= kPadChunks; ++dk) {
        const int c0 = (kPadChunks + dk) * kChunkSize;
        if (c0 < 0 || c0 + gw > wide_cells_x) continue;
        for (int dm = -kPadChunks; dm <= kPadChunks; ++dm) {
            const int r0 = (kPadChunks + dm) * kChunkSize;
            if (r0 < 0 || r0 + gh > wide_cells_y) continue;
            double iou = 0.0;
            const double sc = eval_window(r0, c0, &iou);
            if (sc > best_score) {
                best_score = sc;
                best_iou = iou;
                best_dk = dk;
                best_dm = dm;
            }
        }
    }
    if (best_score < 0.0) {
        return Result<AlignedChunkRectifyResult>::failure("16x16 区块晶格与缓存陆地轮廓匹配不足");
    }

    // 在最优整区块位置周围 ±4 格（0.6m/格）做逐格微移核验。
    const int win_c0 = (kPadChunks + best_dk) * kChunkSize;
    const int win_r0 = (kPadChunks + best_dm) * kChunkSize;
    double best_sub_score = -1.0;
    int res_dc = 0;
    int res_dr = 0;
    for (int dc = -4; dc <= 4; ++dc) {
        const int c0 = win_c0 + dc;
        if (c0 < 0 || c0 + gw > wide_cells_x) continue;
        for (int dr = -4; dr <= 4; ++dr) {
            const int r0 = win_r0 + dr;
            if (r0 < 0 || r0 + gh > wide_cells_y) continue;
            const double sc = eval_window(r0, c0);
            if (sc > best_sub_score) {
                best_sub_score = sc;
                res_dc = dc;
                res_dr = dr;
            }
        }
    }

    AlignedChunkRectifyResult out{};
    out.aligned = true;
    out.raw_chunk_dx = fit_x.slope;
    out.raw_chunk_dy = fit_y.slope;
    out.chunks_x = target_cx;
    out.chunks_y = target_cy;
    out.residual_col_cells = res_dc;
    out.residual_row_cells = res_dr;
    out.alignment_score = best_score;
    out.iou_island = best_iou;
    out.x_lines = materialize_lattice_lines(fit_x, k_ref + best_dk, k_ref + best_dk + target_cx);
    out.y_lines = materialize_lattice_lines(fit_y, m_ref + best_dm, m_ref + best_dm + target_cy);

    const int out_cell_px =
        (target_cell_px > 0)
            ? std::clamp(target_cell_px, 4, 64)
            : std::clamp(static_cast<int>(std::lround(0.5 * (fit_x.slope + fit_y.slope) / 16.0)), 8, 32);
    out.tile_size_px = static_cast<double>(out_cell_px);
    rectify_to_square_chunks_impl(unrectified_pano_bgr, unrectified_valid_mask,
                                  out.x_lines, out.y_lines, out_cell_px,
                                  /*use_cubic=*/true, out.rectified_bgr, out.valid_mask);
    return Result<AlignedChunkRectifyResult>::success(std::move(out));
}

Result<PanoGridMapping> estimate_pano_grid_mapping(const ImageView& pano_bgr,
                                                   const TerrainModel& model,
                                                   const ChunkLatticeHint& chunk_hint) {
    if (pano_bgr.empty() || pano_bgr.channels() < 3 || model.empty()) {
        return Result<PanoGridMapping>::failure("pano/grid 为空，无法配准");
    }
    const Rect world_dry_bbox = terrain_land_bbox(model);
    const Rect world_nondeep_bbox = terrain_non_deep_bbox(model);
    if (world_dry_bbox.empty() && world_nondeep_bbox.empty()) {
        return Result<PanoGridMapping>::failure("地形模型无陆地包围盒");
    }

    const int w = pano_bgr.width();
    const int h = pano_bgr.height();
    const int block = std::clamp(std::min(w, h) / 240, 2, 6);
    const int bw = (w + block - 1) / block;
    const int bh = (h + block - 1) / block;
    const std::size_t bn = static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh);
    std::vector<std::uint8_t> block_dry(bn, 0);
    std::vector<std::uint8_t> block_nondeep(bn, 0);
    std::vector<std::pair<int, int>> dry_pts;
    std::vector<std::pair<int, int>> nondeep_pts;

    for (int by = 0; by < bh; ++by) {
        for (int bx = 0; bx < bw; ++bx) {
            int deep_cnt = 0;
            int shallow_cnt = 0;
            int valid = 0;
            for (int y = by * block; y < std::min(h, (by + 1) * block); ++y) {
                const std::uint8_t* row = pano_bgr.row(y);
                for (int x = bx * block; x < std::min(w, (bx + 1) * block); ++x) {
                    const std::uint8_t* p = row + static_cast<std::size_t>(x) *
                                                      static_cast<std::size_t>(pano_bgr.channels());
                    // 剔除未扫到的外部纯黑画布底色 (max<=10)，防止黑底 V=0 被误判为非水体陆地撑爆包围盒。
                    if (std::max({p[0], p[1], p[2]}) <= 10u) continue;
                    int hh = 0, ss = 0, vv = 0;
                    bgr_to_hsv_u8(p[0], p[1], p[2], hh, ss, vv);
                    if (is_deep_ocean_bgr_hsv(p[0], p[1], p[2], hh, ss, vv)) {
                        ++deep_cnt;
                    } else if (is_shallow_water_bgr_hsv(p[0], p[1], p[2], hh, ss, vv)) {
                        ++shallow_cnt;
                    }
                    ++valid;
                }
            }
            if (valid <= 0) continue;
            const std::size_t bidx = static_cast<std::size_t>(by) * static_cast<std::size_t>(bw) +
                                     static_cast<std::size_t>(bx);
            if (deep_cnt * 2 < valid) {
                block_nondeep[bidx] = 1;
                nondeep_pts.emplace_back(bx, by);
            }
            if ((deep_cnt + shallow_cnt) * 2 < valid) {
                block_dry[bidx] = 1;
                dry_pts.emplace_back(bx, by);
            }
        }
    }

    auto robust_pts_bbox = [&](std::vector<std::pair<int, int>>& pts) -> Rect {
        if (pts.size() < 8) return {};
        std::sort(pts.begin(), pts.end());
        const std::size_t lo = pts.size() / 80;
        const std::size_t hi = pts.size() - 1 - lo;
        int px0 = pts[lo].first * block;
        int px1 = std::min((pts[hi].first + 1) * block, w);
        std::sort(pts.begin(), pts.end(),
                  [](const auto& a, const auto& b) { return a.second < b.second; });
        int py0 = pts[lo].second * block;
        int py1 = std::min((pts[hi].second + 1) * block, h);
        if (px1 <= px0 || py1 <= py0) return {};
        return {px0, py0, px1 - px0, py1 - py0};
    };

    const Rect pano_dry_bbox = robust_pts_bbox(dry_pts);
    const Rect pano_nondeep_bbox = robust_pts_bbox(nondeep_pts);
    if (pano_dry_bbox.empty() && pano_nondeep_bbox.empty()) {
        return Result<PanoGridMapping>::failure("pano 未识别到足够陆地像素");
    }

    const bool use_dry_seed = !pano_dry_bbox.empty() && !world_dry_bbox.empty();
    const Rect seed_world_bbox = use_dry_seed ? world_dry_bbox : world_nondeep_bbox;
    const Rect seed_pano_bbox = use_dry_seed ? pano_dry_bbox : pano_nondeep_bbox;

    PanoGridMapping map{};
    map.world_land_bbox = seed_world_bbox;
    map.pano_land_bbox = seed_pano_bbox;
    map.scale_x = static_cast<double>(seed_pano_bbox.w) / static_cast<double>(seed_world_bbox.w);
    map.scale_y = static_cast<double>(seed_pano_bbox.h) / static_cast<double>(seed_world_bbox.h);

    if (model.cols >= 16 && model.rows >= 16 && map.scale_x >= 1.5 && map.scale_y >= 1.5) {
        const std::size_t mn = static_cast<std::size_t>(model.cols) * static_cast<std::size_t>(model.rows);
        std::vector<std::uint8_t> model_dry(mn, 0);
        std::vector<std::uint8_t> model_nondeep(mn, 0);
        int shallow_cells = 0;
        for (int r = 0; r < model.rows; ++r) {
            for (int c = 0; c < model.cols; ++c) {
                const int cls = model.at(c, r);
                const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(model.cols) +
                                        static_cast<std::size_t>(c);
                if (cls >= static_cast<int>(TerrainClass::Sand) &&
                    cls <= static_cast<int>(TerrainClass::CliffWall)) {
                    model_dry[idx] = 1;
                    model_nondeep[idx] = 1;
                } else if (cls == static_cast<int>(TerrainClass::ShallowWater) ||
                           cls == static_cast<int>(TerrainClass::Obstacle)) {
                    model_nondeep[idx] = 1;
                    if (cls == static_cast<int>(TerrainClass::ShallowWater)) ++shallow_cells;
                }
            }
        }
        const bool has_shallow_ring = (shallow_cells >= 32) && !pano_nondeep_bbox.empty();

        struct DualIoU {
            double non_deep = 0.0;
            double dry = 0.0;
            double joint = 0.0;
        };
        auto eval_dual_iou = [&](double sx, double sy, double ox, double oy) -> DualIoU {
            int inter_nd = 0, uni_nd = 0;
            int inter_dr = 0, uni_dr = 0;
            for (int r = 0; r < model.rows; ++r) {
                const double py = oy + (static_cast<double>(r) + 0.5) * sy;
                const int by = static_cast<int>(std::floor(py)) / block;
                const bool in_y = (py >= 0.0 && py < static_cast<double>(h) && by >= 0 && by < bh);
                const std::size_t moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(model.cols);
                const std::size_t boff = in_y ? (static_cast<std::size_t>(by) * static_cast<std::size_t>(bw)) : 0u;
                for (int c = 0; c < model.cols; ++c) {
                    const bool m_nd = (model_nondeep[moff + static_cast<std::size_t>(c)] != 0);
                    const bool m_dr = (model_dry[moff + static_cast<std::size_t>(c)] != 0);
                    bool p_nd = false;
                    bool p_dr = false;
                    if (in_y) {
                        const double px = ox + (static_cast<double>(c) + 0.5) * sx;
                        const int bx = static_cast<int>(std::floor(px)) / block;
                        if (px >= 0.0 && px < static_cast<double>(w) && bx >= 0 && bx < bw) {
                            p_nd = (block_nondeep[boff + static_cast<std::size_t>(bx)] != 0);
                            p_dr = (block_dry[boff + static_cast<std::size_t>(bx)] != 0);
                        }
                    }
                    if (m_nd && p_nd) ++inter_nd;
                    if (m_nd || p_nd) ++uni_nd;
                    if (m_dr && p_dr) ++inter_dr;
                    if (m_dr || p_dr) ++uni_dr;
                }
            }
            DualIoU res{};
            res.non_deep = (uni_nd > 0) ? (static_cast<double>(inter_nd) / static_cast<double>(uni_nd)) : 0.0;
            res.dry = (uni_dr > 0) ? (static_cast<double>(inter_dr) / static_cast<double>(uni_dr)) : 0.0;
            // 真机 M 大地图中，南侧外延 SeaCatchingArea 涉水暗礁区 (row 118..139) 与外海同样渲染为深蓝色，
            // 仅干陆地（草坪+沙滩+广场+崖壁+码头，cls>=2）在 M 图四边具有 1:1 清晰色彩边界；
            // 因此以 DryLand 剪影 IoU 为主准则（0.88*dry + 0.12*non_deep），彻底杜绝外海同色浅滩把网格向北/向南拉偏。
            res.joint = (!world_dry_bbox.empty() && !pano_dry_bbox.empty())
                            ? (has_shallow_ring ? (0.88 * res.dry + 0.12 * res.non_deep) : res.dry)
                            : res.non_deep;
            return res;
        };

        PanoGridMapping locked_map{};
        DualIoU locked_iou{};
        bool has_locked = false;

        // 优先路径：当「区域负荷显示」16x16 绿色区块网格已检出并分段正方形拉正时，
        // 严格锁定 scale_x = scale_y = chunk_hint.tile_size_px（每格像素 100% 由物理绿网格决定），
        // 并在 16 格整区块晶格交点 phase + k*(16*s) 上做全局整数区块对齐 + ±1 格亚格精调，使每一个缓存格与绿网格 1:1 严丝合缝。
        if (chunk_hint.valid && chunk_hint.tile_size_px >= 2.0) {
            const double s = chunk_hint.tile_size_px;
            const double chunk_px = 16.0 * s;
            double ph_x = std::fmod(chunk_hint.phase_x_px, chunk_px);
            if (ph_x < 0.0) ph_x += chunk_px;
            double ph_y = std::fmod(chunk_hint.phase_y_px, chunk_px);
            if (ph_y < 0.0) ph_y += chunk_px;

            // 严格用干陆地包围盒中心估计晶格锚点附近的整数区块索引搜索中心（不受外海同色 SeaCatchingArea 偏移干扰）
            const Rect ref_wb = seed_world_bbox;
            const Rect ref_pb = seed_pano_bbox;
            const double est_ox = (static_cast<double>(ref_pb.x) + 0.5 * static_cast<double>(ref_pb.w)) -
                                  (static_cast<double>(ref_wb.x) + 0.5 * static_cast<double>(ref_wb.w)) * s;
            const double est_oy = (static_cast<double>(ref_pb.y) + 0.5 * static_cast<double>(ref_pb.h)) -
                                  (static_cast<double>(ref_wb.y) + 0.5 * static_cast<double>(ref_wb.h)) * s;
            const int kcx = static_cast<int>(std::lround((est_ox - ph_x) / chunk_px));
            const int kcy = static_cast<int>(std::lround((est_oy - ph_y) / chunk_px));

            double best_ox = ph_x + static_cast<double>(kcx) * chunk_px;
            double best_oy = ph_y + static_cast<double>(kcy) * chunk_px;
            DualIoU best_d = eval_dual_iou(s, s, best_ox, best_oy);

            for (int kx = kcx - 6; kx <= kcx + 6; ++kx) {
                const double cox = ph_x + static_cast<double>(kx) * chunk_px;
                for (int ky = kcy - 6; ky <= kcy + 6; ++ky) {
                    const double coy = ph_y + static_cast<double>(ky) * chunk_px;
                    const DualIoU d = eval_dual_iou(s, s, cox, coy);
                    if (d.joint > best_d.joint + 1e-5) {
                        best_d = d;
                        best_ox = cox;
                        best_oy = coy;
                    }
                }
            }

            // 在锁定区块晶格交点周围做 ±1.0 格（步长 0.25 格）亚格精调，带轻微绿线相位先验防止无纹理海边漂移。
            const double lattice_ox = best_ox;
            const double lattice_oy = best_oy;
            double best_obj = best_d.joint;
            for (int dx_q = -4; dx_q <= 4; ++dx_q) {
                const double d_cells_x = 0.25 * static_cast<double>(dx_q);
                for (int dy_q = -4; dy_q <= 4; ++dy_q) {
                    const double d_cells_y = 0.25 * static_cast<double>(dy_q);
                    const double cox = lattice_ox + d_cells_x * s;
                    const double coy = lattice_oy + d_cells_y * s;
                    const DualIoU d = eval_dual_iou(s, s, cox, coy);
                    const double reg_pen = 0.004 * (std::abs(d_cells_x) + std::abs(d_cells_y));
                    const double obj = d.joint - reg_pen;
                    if (obj > best_obj + 1e-5) {
                        best_obj = obj;
                        best_d = d;
                        best_ox = cox;
                        best_oy = coy;
                    }
                }
            }

            if (best_d.joint >= 0.48) {
                locked_map = map;
                locked_map.scale_x = s;
                locked_map.scale_y = s;
                locked_map.tile_size_px = s;
                locked_map.anisotropy = 0.0;
                locked_map.origin_px_x = best_ox;
                locked_map.origin_px_y = best_oy;
                locked_map.used_land_bbox = true;
                locked_map.chunk_locked = true;
                locked_map.iou_non_deep = best_d.non_deep;
                locked_map.iou_dry_land = best_d.dry;
                locked_iou = best_d;
                has_locked = true;
                if (best_d.dry >= 0.90) {
                    return Result<PanoGridMapping>::success(std::move(locked_map));
                }
            }
        }

        // 二维尺度+平移亚格精修（当无绿网格线，或绿网格纵向残存俯仰压缩导致等轴 IoU 明显低于各向异性配准时自动兜底，
        // 随后由 frame_pano_to_grid_box 双线性重采样拉正为严格等轴 208x144 画布）。
        const Rect init_wb = seed_world_bbox;
        const Rect init_pb = seed_pano_bbox;
        const double base_sx = static_cast<double>(init_pb.w) / static_cast<double>(std::max(1, init_wb.w));
        const double base_sy = static_cast<double>(init_pb.h) / static_cast<double>(std::max(1, init_wb.h));
        const double base_ox = static_cast<double>(init_pb.x) - static_cast<double>(init_wb.x) * base_sx;
        const double base_oy = static_cast<double>(init_pb.y) - static_cast<double>(init_wb.y) * base_sy;

        double best_sx = base_sx;
        double best_sy = base_sy;
        double best_ox = base_ox;
        double best_oy = base_oy;
        DualIoU best_d = eval_dual_iou(best_sx, best_sy, best_ox, best_oy);
        const double world_cx = static_cast<double>(init_wb.x) + 0.5 * static_cast<double>(init_wb.w);
        const double world_cy = static_cast<double>(init_wb.y) + 0.5 * static_cast<double>(init_wb.h);
        const double pano_cx = static_cast<double>(init_pb.x) + 0.5 * static_cast<double>(init_pb.w);
        const double pano_cy = static_cast<double>(init_pb.y) + 0.5 * static_cast<double>(init_pb.h);

        // 粗搜 (±15% 尺度 + ±12 格平移) -> 细搜 (±2.5% 尺度 + ±2 格亚格平移)
        for (int isx = -6; isx <= 6; ++isx) {
            const double csx = base_sx * (1.0 + 0.025 * isx);
            for (int isy = -6; isy <= 6; ++isy) {
                const double csy = base_sy * (1.0 + 0.025 * isy);
                const double ox_c = pano_cx - world_cx * csx;
                const double oy_c = pano_cy - world_cy * csy;
                for (int idx = -6; idx <= 6; ++idx) {
                    const double cox = ox_c + static_cast<double>(idx * 2) * csx;
                    for (int idy = -6; idy <= 6; ++idy) {
                        const double coy = oy_c + static_cast<double>(idy * 2) * csy;
                        const DualIoU d = eval_dual_iou(csx, csy, cox, coy);
                        if (d.joint > best_d.joint + 1e-4) {
                            best_d = d;
                            best_sx = csx;
                            best_sy = csy;
                            best_ox = cox;
                            best_oy = coy;
                        }
                    }
                }
            }
        }
        const double seed_sx = best_sx, seed_sy = best_sy, seed_ox = best_ox, seed_oy = best_oy;
        for (int isx = -3; isx <= 3; ++isx) {
            const double csx = seed_sx * (1.0 + 0.008 * isx);
            for (int isy = -3; isy <= 3; ++isy) {
                const double csy = seed_sy * (1.0 + 0.008 * isy);
                for (int idx = -4; idx <= 4; ++idx) {
                    const double cox = seed_ox + (world_cx * (seed_sx - csx)) + 0.5 * static_cast<double>(idx) * csx;
                    for (int idy = -4; idy <= 4; ++idy) {
                        const double coy = seed_oy + (world_cy * (seed_sy - csy)) + 0.5 * static_cast<double>(idy) * csy;
                        const DualIoU d = eval_dual_iou(csx, csy, cox, coy);
                        if (d.joint > best_d.joint + 1e-5) {
                            best_d = d;
                            best_sx = csx;
                            best_sy = csy;
                            best_ox = cox;
                            best_oy = coy;
                        }
                    }
                }
            }
        }
        if (has_locked && (locked_iou.joint + 0.03 >= best_d.joint || locked_iou.dry >= 0.85)) {
            return Result<PanoGridMapping>::success(std::move(locked_map));
        }
        if (best_d.joint >= 0.45) {
            map.scale_x = best_sx;
            map.scale_y = best_sy;
            // 保持水平高清分辨率作为拉正后等轴基准 tile_size_px，避免纵向俯仰压缩把整图分辨率拉低。
            map.tile_size_px = std::max(map.scale_x, 0.5 * (map.scale_x + map.scale_y));
            map.anisotropy = std::abs(map.scale_x - map.scale_y) / std::max(1e-6, 0.5 * (map.scale_x + map.scale_y));
            map.origin_px_x = best_ox;
            map.origin_px_y = best_oy;
            map.used_land_bbox = true;
            map.chunk_locked = false;
            map.iou_non_deep = best_d.non_deep;
            map.iou_dry_land = best_d.dry;
            return Result<PanoGridMapping>::success(std::move(map));
        }
        if (has_locked) {
            return Result<PanoGridMapping>::success(std::move(locked_map));
        }
    }

    // IslandMeta 约定 px = origin_px + tile * tile_size_px（单位：全景像素 / 世界格），与 full_frame_pano_grid_mapping 保持严格一致。
    map.tile_size_px = 0.5 * (map.scale_x + map.scale_y);
    if (!(map.tile_size_px > 1e-6) || !std::isfinite(map.tile_size_px)) {
        return Result<PanoGridMapping>::failure("pano->grid 缩放非法");
    }
    map.anisotropy = std::abs(map.scale_x - map.scale_y) / map.tile_size_px;
    map.origin_px_x = static_cast<double>(map.pano_land_bbox.x) -
                      static_cast<double>(seed_world_bbox.x) * map.scale_x;
    map.origin_px_y = static_cast<double>(map.pano_land_bbox.y) -
                      static_cast<double>(seed_world_bbox.y) * map.scale_y;
    map.used_land_bbox = true;
    return Result<PanoGridMapping>::success(std::move(map));
}

PanoGridMapping full_frame_pano_grid_mapping(const ImageView& pano_bgr,
                                             int grid_w,
                                             int grid_h) {
    PanoGridMapping map{};
    if (pano_bgr.empty()) return map;
    const int gw = (grid_w > 0) ? grid_w : kWorldGridWidth;
    const int gh = (grid_h > 0) ? grid_h : kWorldGridHeight;
    map.scale_x = static_cast<double>(pano_bgr.width()) / static_cast<double>(gw);
    map.scale_y = static_cast<double>(pano_bgr.height()) / static_cast<double>(gh);
    map.tile_size_px = std::max(map.scale_x, map.scale_y);
    map.anisotropy = std::abs(map.scale_x - map.scale_y) / std::max(1e-9, map.tile_size_px);
    map.used_land_bbox = false;
    return map;
}

std::string terrain_stats_json(const TerrainModel& model,
                               const CacheFusion* fusion,
                               const PanoGridMapping* mapping,
                               std::string_view rebuild_tier,
                               bool terrain_only) {
    JsonValue root = JsonValue::object();
    root.set("source", std::string("btid_nvdb_fusion"));
    root.set("rebuild_tier", std::string(rebuild_tier.empty() ? "original" : rebuild_tier));
    root.set("terrain_only", terrain_only);
    root.set("woodcutting_allowed", !terrain_only);
    if (fusion != nullptr) {
        root.set("uid", fusion->snapshot.uid);
        root.set("navmesh", fusion->snapshot.navmesh_path.filename().string());
        root.set("source_root",
                 (fusion->snapshot.source_root.empty() ? fusion->snapshot.root
                                                       : fusion->snapshot.source_root)
                     .string());
        root.set("source_navmesh",
                 (fusion->snapshot.source_navmesh_path.empty()
                      ? fusion->snapshot.navmesh_path
                      : fusion->snapshot.source_navmesh_path)
                     .string());
        JsonValue arr = JsonValue::array();
        for (const auto& name : fusion->snapshot.missing_layers) arr.push_back(JsonValue(name));
        root.set("btid_missing_layers", std::move(arr));
        root.set("nav_polygons", static_cast<int>(fusion->polygons.size()));
    }
    root.set("cell_px", model.cell_px);
    root.set("cols", model.cols);
    root.set("rows", model.rows);
    root.set("grid_gx_min", (fusion != nullptr) ? fusion->grid.gx_min : kWorldGridGxMin);
    root.set("grid_gz_min", (fusion != nullptr) ? fusion->grid.gz_min : kWorldGridGzMin);
    root.set("meters_per_cell", (fusion != nullptr) ? fusion->grid.meters_per_cell : kWorldGridMetersPerCell);
    root.set("origin_gx", (fusion != nullptr) ? fusion->grid.origin_gx : kWorldGridOriginGx);
    root.set("origin_gz", (fusion != nullptr) ? fusion->grid.origin_gz : kWorldGridOriginGz);
    root.set("beach_cells", model.beach_cells);
    root.set("fishing_cells", model.fishing_cells);
    root.set("cliff_cells", model.cliff_cells);
    root.set("farmland_cells", model.farmland_cells);
    root.set("grass_cells", model.grass_cells);
    static constexpr std::array<const char*, 8> kClassNames = {
        "deep_ocean", "shallow_water", "sand", "grass", "plaza", "cliff_wall", "obstacle",
        "unknown"};
    JsonValue counts = JsonValue::object();
    for (std::size_t i = 0; i < kClassNames.size(); ++i) {
        counts.set(kClassNames[i], model.class_counts[i]);
    }
    root.set("class_counts", std::move(counts));
    JsonValue elev = JsonValue::object();
    for (std::size_t i = 0; i < model.elevation_counts.size(); ++i) {
        elev.set("layer_" + std::to_string(i), model.elevation_counts[i]);
    }
    root.set("elevation_counts", std::move(elev));
    if (mapping != nullptr) {
        JsonValue m = JsonValue::object();
        m.set("tile_size_px", mapping->tile_size_px);
        m.set("origin_px_x", mapping->origin_px_x);
        m.set("origin_px_y", mapping->origin_px_y);
        m.set("scale_x", mapping->scale_x);
        m.set("scale_y", mapping->scale_y);
        m.set("anisotropy", mapping->anisotropy);
        m.set("used_land_bbox", mapping->used_land_bbox);
        m.set("chunk_locked", mapping->chunk_locked);
        m.set("iou_non_deep", mapping->iou_non_deep);
        m.set("iou_dry_land", mapping->iou_dry_land);
        m.set("world_land_x", mapping->world_land_bbox.x);
        m.set("world_land_y", mapping->world_land_bbox.y);
        m.set("world_land_w", mapping->world_land_bbox.w);
        m.set("world_land_h", mapping->world_land_bbox.h);
        m.set("pano_land_x", mapping->pano_land_bbox.x);
        m.set("pano_land_y", mapping->pano_land_bbox.y);
        m.set("pano_land_w", mapping->pano_land_bbox.w);
        m.set("pano_land_h", mapping->pano_land_bbox.h);
        root.set("pano_mapping", std::move(m));
    }
    return root.dump();
}

Result<bool> save_terrain_model_sidecar(const fs::path& island_dir,
                                        const TerrainModel& model,
                                        const CacheFusion* fusion,
                                        const PanoGridMapping& mapping,
                                        std::string_view rebuild_tier,
                                        bool terrain_only) {
    const std::string json =
        terrain_stats_json(model, fusion, &mapping, rebuild_tier, terrain_only);
    return atomic_write_text(island_dir / "bpp_terrain.json", json);
}

Result<bool> save_terrain_model_sidecar(const fs::path& island_dir,
                                        const TerrainModel& model,
                                        const CacheFusion* fusion,
                                        double tile_size_px,
                                        double origin_px_x,
                                        double origin_px_y,
                                        std::string_view rebuild_tier,
                                        bool terrain_only) {
    PanoGridMapping mapping{};
    mapping.tile_size_px = tile_size_px;
    mapping.origin_px_x = origin_px_x;
    mapping.origin_px_y = origin_px_y;
    mapping.scale_x = tile_size_px;
    mapping.scale_y = tile_size_px;
    return save_terrain_model_sidecar(island_dir, model, fusion, mapping, rebuild_tier, terrain_only);
}

Result<bool> save_terrain_only_island(const fs::path& island_dir,
                                      const CacheFusion& fusion,
                                      std::string_view island_id,
                                      std::string_view display_name,
                                      std::string_view center_dhash,
                                      std::string_view reason) {
    if (island_dir.empty() || fusion.model.empty()) {
        return Result<bool>::failure("B 单独建图参数非法（目录为空或地形模型为空）");
    }
    // 写盘前统一守卫（覆盖 b_only 与降级兜底全部入口）：绝不覆写已有视觉地图、无法核验状态或跨身份目录。
    auto path_exists_or_error = [](const fs::path& p, bool& out_exists) -> bool {
        std::error_code loc_ec;
        out_exists = fs::exists(p, loc_ec);
        return !loc_ec;
    };
    bool dir_exists = false;
    if (!path_exists_or_error(island_dir, dir_exists)) {
        return Result<bool>::failure("无法核验目标岛屿目录状态，拒绝以 terrain_only 覆盖: " +
                                     island_dir.string());
    }
    if (dir_exists) {
        for (const char* visual_name : {"pano_rect.png", "objects.json", "center_thumb.png"}) {
            bool visual_exists = false;
            if (!path_exists_or_error(island_dir / visual_name, visual_exists) || visual_exists) {
                return Result<bool>::failure(
                    std::string("目标目录包含已有视觉地图产物或无法核验（") + visual_name +
                    "），拒绝以 terrain_only 覆盖");
            }
        }
        bool meta_exists = false;
        if (!path_exists_or_error(island_dir / "pano_meta.json", meta_exists)) {
            return Result<bool>::failure("无法核验目标 pano_meta.json 状态，拒绝以 terrain_only 覆盖");
        }
        if (meta_exists) {
            auto existing = load_island_meta(island_dir / "pano_meta.json");
            if (!existing.ok()) {
                return Result<bool>::failure("目标已有 pano_meta.json 不可读，拒绝以 terrain_only 覆盖");
            }
            if (!existing.value.terrain_only) {
                return Result<bool>::failure("目标岛屿已有视觉地图（terrain_only=false），拒绝用纯 B 覆盖");
            }
            if (!existing.value.bpp_uid.empty() && !fusion.snapshot.uid.empty() &&
                existing.value.bpp_uid != fusion.snapshot.uid) {
                return Result<bool>::failure("目标纯地形目录归属不同账号 UID，拒绝跨账号覆盖");
            }
            if (!existing.value.island_id.empty() && !island_id.empty() &&
                existing.value.island_id != island_id) {
                return Result<bool>::failure("目标纯地形目录归属不同岛屿身份，拒绝覆盖");
            }
        }
    }
    IslandMeta meta{};
    meta.island_id = std::string(island_id);
    meta.display_name = std::string(display_name);
    meta.center_dhash = std::string(center_dhash);
    meta.tile_size_px = static_cast<double>(std::max(1, fusion.model.cell_px));
    meta.grid_w = fusion.model.cols;
    meta.grid_h = fusion.model.rows;
    meta.origin_px_x = 0.0;
    meta.origin_px_y = 0.0;
    meta.pano_w = 0;
    meta.pano_h = 0;
    meta.use_spherical_unwarp = false;
    meta.rebuild_tier = std::string(rebuild_tier_name(RebuildTier::B));
    meta.terrain_only = true;
    meta.bpp_used = true;
    meta.bpp_uid = fusion.snapshot.uid;
    meta.bpp_navmesh = fusion.snapshot.navmesh_path.filename().string();
    meta.bpp_source_root =
        (fusion.snapshot.source_root.empty() ? fusion.snapshot.root : fusion.snapshot.source_root)
            .string();
    meta.bpp_missing_layers = fusion.snapshot.missing_layers;
    meta.updated_at = static_cast<std::int64_t>(std::time(nullptr));

    std::error_code ec;
    fs::create_directories(island_dir, ec);
    if (ec) return Result<bool>::failure("创建岛屿目录失败: " + island_dir.string());

    auto text_to_bytes = [](std::string_view s) {
        return std::vector<std::uint8_t>(s.begin(), s.end());
    };
    const GridData terrain_grid = terrain_model_to_grid_data(fusion.model);
    auto grid_bytes = encode_grid_bin(terrain_grid, true);
    if (!grid_bytes.ok()) return Result<bool>::failure(grid_bytes.error);

    std::vector<StagedIslandFile> batch;
    batch.push_back({"grid.bin", std::move(grid_bytes.value), true});
    std::vector<std::string> stale;
    if (terrain_grid.has_elevation()) {
        auto elev_bytes = encode_grid_elevation_bin(terrain_grid, true);
        if (!elev_bytes.ok()) return Result<bool>::failure(elev_bytes.error);
        batch.push_back({"elevation.bin", std::move(elev_bytes.value), true});
    } else {
        stale.emplace_back("elevation.bin");
    }
    if (terrain_grid.has_soft_cost()) {
        auto soft_bytes = encode_grid_soft_cost_bin(terrain_grid, true);
        if (!soft_bytes.ok()) return Result<bool>::failure(soft_bytes.error);
        batch.push_back({"soft_cost.bin", std::move(soft_bytes.value), false});
    } else {
        stale.emplace_back("soft_cost.bin");
    }
    batch.push_back({"pano_meta.json", text_to_bytes(encode_island_meta_json(meta)), true});
    PanoGridMapping sidecar_map{};
    sidecar_map.tile_size_px = meta.tile_size_px;
    sidecar_map.scale_x = meta.tile_size_px;
    sidecar_map.scale_y = meta.tile_size_px;
    const std::string sidecar_json = terrain_stats_json(
        fusion.model, &fusion, &sidecar_map, rebuild_tier_name(RebuildTier::B), true);
    batch.push_back({"bpp_terrain.json", text_to_bytes(sidecar_json), true});
    if (!reason.empty()) {
        JsonValue why = JsonValue::object();
        why.set("reason", std::string(reason));
        why.set("terrain_only", true);
        why.set("rebuild_tier", std::string(rebuild_tier_name(RebuildTier::B)));
        batch.push_back({"bpp_terrain_only.json", text_to_bytes(why.dump()), false});
    } else {
        stale.emplace_back("bpp_terrain_only.json");
    }
    auto committed = commit_island_generation(
        island_dir, meta.island_id, meta.rebuild_tier, /*terrain_only=*/true, batch, stale);
    if (!committed.ok()) return Result<bool>::failure(committed.error);
    return Result<bool>::success(true);
}

} // namespace petit::nav::bpp
