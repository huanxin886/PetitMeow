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

std::string lower_ascii(std::string s) {
    for (char& ch : s) {
        const auto uc = static_cast<unsigned char>(ch);
        if (uc >= 'A' && uc <= 'Z') ch = static_cast<char>(uc - 'A' + 'a');
    }
    return s;
}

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

std::string sha256_hex24(std::string_view text) {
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
                add(sub);
            }
        }
    };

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
    std::vector<std::string>& rejected) {
    std::vector<CacheSnapshot> out;
    const fs::path nav_root = root / "Navmesh";
    const fs::path btid_root = root / "BlockTerrainInfo";
    std::error_code ec;
    if (!fs::is_directory(nav_root, ec) || !fs::is_directory(btid_root, ec)) return out;
    const std::string prefix = key.prefix();
    for (const auto& entry : fs::directory_iterator(nav_root, ec)) {
        if (ec) break;
        if (!entry.is_directory(ec)) continue;
        std::string uid;
        if (!is_uid_dir_name(entry.path().filename().string(), uid)) continue;
        const fs::path layer_dir = btid_root / ("Uid_" + uid);
        if (!fs::is_directory(layer_dir, ec)) {
            rejected.push_back("Uid_" + uid + ": BlockTerrainInfo/Uid 目录缺失");
            continue;
        }
        LayerPathMap layers;
        std::vector<std::string> all_missing;
        std::vector<std::string> required_missing;
        for (const auto layer : kRequiredLayers) {
            const fs::path p = layer_dir / (prefix + "_" + std::string(layer) + ".bin");
            const bool exists = fs::is_regular_file(p, ec);
            if (exists) layers.emplace(std::string(layer), p);
            else all_missing.emplace_back(layer);
        }
        for (const auto layer : required_layers) {
            const fs::path p = layer_dir / (prefix + "_" + std::string(layer) + ".bin");
            if (!fs::is_regular_file(p, ec)) required_missing.emplace_back(layer);
        }
        if (!required_missing.empty()) {
            std::string msg = "Uid_" + uid + ": missing=";
            for (std::size_t i = 0; i < required_missing.size(); ++i) {
                if (i != 0) msg += ",";
                msg += required_missing[i];
            }
            rejected.push_back(std::move(msg));
            continue;
        }
        std::vector<fs::path> nav_files;
        for (const auto& f : fs::directory_iterator(entry.path(), ec)) {
            if (ec) break;
            if (!f.is_regular_file(ec)) continue;
            if (navmesh_name_matches(f.path().filename().string(), prefix)) {
                nav_files.push_back(f.path());
            }
        }
        if (nav_files.empty()) {
            rejected.push_back("Uid_" + uid + ": navmesh_" + prefix + "_*.nav 缺失");
            continue;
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
    }
    return out;
}

} // namespace

std::vector<CacheSnapshot> enumerate_valid_sets(const fs::path& root,
                                                const MapKey& key,
                                                std::span<const std::string_view> required_layers) {
    std::vector<std::string> rejected;
    return enumerate_valid_sets_impl(root, key, required_layers, rejected);
}

CacheDiscovery discover_cache_snapshots(const MapKey& key,
                                        const fs::path& game_path,
                                        std::string_view android_package) {
    CacheDiscovery result;
    result.candidate_roots = collect_candidate_cache_roots(game_path, android_package);
    std::vector<std::string> rejected;
    for (const auto& root : result.candidate_roots) {
        auto sets = enumerate_valid_sets_impl(root, key, kRequiredLayers, rejected);
        result.snapshots.insert(result.snapshots.end(),
                                std::make_move_iterator(sets.begin()),
                                std::make_move_iterator(sets.end()));
    }
    if (result.snapshots.empty()) {
        // 手机端实测只生成 6 层（无 Farmland）。严格 7 层零命中后，仅放宽 Farmland。
        const auto relaxed = layers_without_farmland();
        for (const auto& root : result.candidate_roots) {
            auto sets = enumerate_valid_sets_impl(root, key, relaxed, rejected);
            if (!sets.empty()) {
                result.snapshots = std::move(sets);
                result.used_relaxed_farmland = true;
                break;
            }
        }
    }
    std::error_code ec;
    std::stable_sort(result.snapshots.begin(), result.snapshots.end(),
                     [&](const CacheSnapshot& a, const CacheSnapshot& b) {
                         return fs::last_write_time(a.navmesh_path, ec) >
                                fs::last_write_time(b.navmesh_path, ec);
                     });
    result.rejected = std::move(rejected);
    return result;
}

namespace {

std::uint64_t file_mtime_ticks(const fs::path& path) {
    std::error_code ec;
    const auto t = fs::last_write_time(path, ec);
    if (ec) return 0;
    return static_cast<std::uint64_t>(t.time_since_epoch().count());
}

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
};

using ManifestMap = std::map<std::string, ManifestEntry, std::less<>>;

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
        if (first) {
            first = false;
            if (line.rfind("PETIT_BPP_SNAPSHOT_V1", 0) != 0) return false;
            continue;
        }
        if (line.rfind("uid\t", 0) == 0) {
            uid = line.substr(4);
        } else if (line.rfind("source\t", 0) == 0) {
            source_root = line.substr(7);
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
            ManifestEntry e{};
            e.size = static_cast<std::uint64_t>(std::strtoull(line.substr(0, t1).c_str(), nullptr, 10));
            e.ticks = static_cast<std::uint64_t>(std::strtoull(line.substr(t1 + 1, t2 - t1 - 1).c_str(), nullptr, 10));
            entries[line.substr(t2 + 1)] = e;
        }
    }
    return !uid.empty();
}

Result<bool> write_manifest(const fs::path& path,
                            std::string_view uid,
                            const fs::path& source_root,
                            const std::vector<std::string>& missing_layers,
                            const ManifestMap& entries) {
    std::ostringstream out;
    out << "PETIT_BPP_SNAPSHOT_V1\n";
    out << "uid\t" << uid << "\n";
    out << "source\t" << source_root.generic_string() << "\n";
    out << "missing\t";
    for (std::size_t i = 0; i < missing_layers.size(); ++i) {
        if (i != 0) out << ',';
        out << missing_layers[i];
    }
    out << "\n";
    for (const auto& [rel, e] : entries) {
        out << e.size << '\t' << e.ticks << '\t' << rel << "\n";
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

namespace {

// 无权限列出游戏缓存时，用 root 只拷贝当前 map 的 Navmesh + BTID 文件；
// cp -p -u 按源 mtime 增量，未更新的文件不会重拷。
Result<bool> privileged_sync_tree(const fs::path& destination_root,
                                  const MapKey& key,
                                  const fs::path& game_path,
                                  std::string_view android_package) {
    std::vector<fs::path> roots;
    if (!game_path.empty()) {
        std::error_code ec;
        roots.push_back(fs::is_regular_file(game_path, ec) ? game_path.parent_path() : game_path);
    }
    if (!android_package.empty()) {
        const std::string pkg(android_package);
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
            << "done; chmod -R a+rX \"$D\" 2>/dev/null; true";
        auto res = run_su_shell(cmd.str());
        if (!res.ok()) continue;
        std::error_code ec;
        if (!fs::is_directory(destination_root / "Navmesh", ec) ||
            !fs::is_directory(destination_root / "BlockTerrainInfo", ec)) {
            continue;
        }
        std::vector<std::string> rejected;
        auto sets = enumerate_valid_sets_impl(destination_root, key, kRequiredLayers, rejected);
        if (sets.empty()) {
            const auto relaxed = layers_without_farmland();
            sets = enumerate_valid_sets_impl(destination_root, key, relaxed, rejected);
        }
        if (sets.empty()) continue;
        std::error_code sort_ec;
        std::stable_sort(sets.begin(), sets.end(), [&](const CacheSnapshot& a, const CacheSnapshot& b) {
            return fs::last_write_time(a.navmesh_path, sort_ec) >
                   fs::last_write_time(b.navmesh_path, sort_ec);
        });
        auto& snap = sets.front();
        ManifestMap entries;
        auto add_entry = [&](const fs::path& p, const std::string& rel) {
            std::error_code size_ec;
            const auto sz = fs::file_size(p, size_ec);
            if (size_ec) return false;
            entries[rel] = ManifestEntry{static_cast<std::uint64_t>(sz),
                                          file_mtime_ticks(p)};
            return true;
        };
        if (!add_entry(snap.navmesh_path,
                       "Navmesh/Uid_" + snap.uid + "/" +
                           snap.navmesh_path.filename().string())) {
            continue;
        }
        bool layers_ok = true;
        for (const auto& [layer, path] : snap.layer_paths) {
            if (!add_entry(path, "BlockTerrainInfo/Uid_" + snap.uid + "/" +
                                    path.filename().string())) {
                layers_ok = false;
                break;
            }
        }
        if (!layers_ok) continue;
        auto written = write_manifest(manifest_path_for(destination_root, key, snap.uid),
                                      snap.uid, root, snap.missing_layers, entries);
        if (!written.ok()) continue;
        return Result<bool>::success(true);
    }
    return Result<bool>::failure("root/Shizuku 复制通道不可用（su 失败且进程无 shell 身份）");
}

} // namespace

Result<CacheSnapshot> load_synced_snapshot(const fs::path& destination_root, const MapKey& key) {
    if (destination_root.empty()) return Result<CacheSnapshot>::failure("快照目录为空");
    std::error_code ec;
    fs::path best_manifest;
    fs::file_time_type best_time{};
    const std::string prefix = "manifest_" + key.prefix() + "_Uid_";
    for (const auto& entry : fs::directory_iterator(destination_root, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) != 0 || name.size() < 4 || name.substr(name.size() - 4) != ".txt") {
            continue;
        }
        const auto mt = fs::last_write_time(entry.path(), ec);
        if (best_manifest.empty() || (!ec && mt > best_time)) {
            best_manifest = entry.path();
            best_time = mt;
        }
    }
    if (best_manifest.empty()) {
        return Result<CacheSnapshot>::failure("无已同步快照 manifest");
    }
    std::string uid, source_root;
    std::vector<std::string> missing_layers;
    ManifestMap entries;
    if (!read_manifest(best_manifest, uid, source_root, missing_layers, entries)) {
        return Result<CacheSnapshot>::failure("已同步快照 manifest 损坏: " + best_manifest.string());
    }
    CacheSnapshot snap{};
    snap.root = destination_root;
    snap.uid = uid;
    snap.source_root = source_root;
    snap.missing_layers = missing_layers;
    for (const auto& [rel, meta] : entries) {
        (void)meta;
        const fs::path p = destination_root / rel;
        if (!fs::is_regular_file(p, ec)) {
            snap.layer_paths.clear();
            snap.navmesh_path.clear();
            return Result<CacheSnapshot>::failure("已同步快照文件缺失: " + p.string());
        }
        if (rel.find("/Navmesh/") != std::string::npos || rel.rfind("Navmesh/", 0) == 0) {
            snap.navmesh_path = p;
        } else {
            const std::string name = p.filename().string();
            const std::string head = key.prefix() + "_";
            if (name.rfind(head, 0) == 0) {
                const std::string layer = name.substr(head.size(), name.size() - head.size() - 4);
                if (layer_from_name(layer).has_value()) snap.layer_paths[layer] = p;
            }
        }
    }
    if (snap.navmesh_path.empty()) {
        return Result<CacheSnapshot>::failure("已同步快照缺少 navmesh");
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

namespace {

Result<CacheSnapshot> sync_read_only_snapshot_impl(const fs::path& destination_root,
                                                   const MapKey& key,
                                                   const fs::path& game_path,
                                                   std::string_view android_package) {
    if (destination_root.empty()) {
        return Result<CacheSnapshot>::failure("快照目标目录为空");
    }
    auto discovery = discover_cache_snapshots(key, game_path, android_package);
    if (discovery.snapshots.empty()) {
#if defined(__ANDROID__)
        std::error_code ignore_ec;
        fs::create_directories(destination_root, ignore_ec);
        if (privileged_sync_tree(destination_root, key, game_path, android_package).ok()) {
            auto synced = load_synced_snapshot(destination_root, key);
            if (synced.ok()) return synced;
        }
#endif
        auto cached = load_synced_snapshot(destination_root, key);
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
    input_paths.push_back(latest.navmesh_path);
    input_rels.push_back("Uid_" + latest.uid + "/Navmesh/" +
                         latest.navmesh_path.filename().string());
    for (const auto& layer : kRequiredLayers) {
        const auto it = latest.layer_paths.find(std::string(layer));
        if (it != latest.layer_paths.end()) {
            input_paths.push_back(it->second);
            input_layers.emplace_back(layer);
            input_rels.push_back("Uid_" + latest.uid + "/BlockTerrainInfo/" +
                                 it->second.filename().string());
        }
    }

    std::error_code ec;
    fs::create_directories(dest_full, ec);
    if (ec) {
        return Result<CacheSnapshot>::failure("创建快照根目录失败: " + dest_full.string());
    }
    ManifestMap current;
    std::string err;
    for (std::size_t i = 0; i < input_paths.size(); ++i) {
        const fs::path& src = input_paths[i];
        const fs::path dst = dest_full / input_rels[i];
        const auto sz = fs::file_size(src, ec);
        if (ec) {
            // 源文件 stat 被拒：已有同尺寸快照可直接用，否则走 su 复制。
            if (fs::is_regular_file(dst, ec) && previous.find(input_rels[i]) != previous.end()) {
                current[input_rels[i]] = previous[input_rels[i]];
                continue;
            }
            auto copied = privileged_copy_file(src, dst);
            if (!copied.ok()) return Result<CacheSnapshot>::failure(copied.error);
            const auto now_sz = file_size_u64(dst);
            current[input_rels[i]] = ManifestEntry{now_sz, 0};
            continue;
        }
        const auto ticks = file_mtime_ticks(src);
        ManifestEntry entry{static_cast<std::uint64_t>(sz), ticks};
        const auto pit = previous.find(input_rels[i]);
        const bool same_source = previous_source.empty() || previous_source == latest.source_root.generic_string();
        const bool unchanged = same_source && pit != previous.end() && pit->second.size == entry.size &&
                               pit->second.ticks == entry.ticks &&
                               fs::is_regular_file(dst, ec) &&
                               file_size_u64(dst) == entry.size;
        if (!unchanged) {
            auto copied = privileged_copy_file(src, dst);
            if (!copied.ok()) return Result<CacheSnapshot>::failure(copied.error);
            const auto after_sz = fs::file_size(src, ec);
            const auto after_ticks = file_mtime_ticks(src);
            if (ec || static_cast<std::uint64_t>(after_sz) != entry.size ||
                after_ticks != entry.ticks) {
                return Result<CacheSnapshot>::failure(
                    "拷贝过程中游戏缓存发生更新，请稍后重试");
            }
        }
        current[input_rels[i]] = entry;
    }
    auto manifest_saved = write_manifest(manifest_path, latest.uid, latest.source_root,
                                         latest.missing_layers, current);
    if (!manifest_saved.ok()) return Result<CacheSnapshot>::failure(manifest_saved.error);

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
                                              std::string_view android_package) {
    return sync_read_only_snapshot_impl(destination_root, key, game_path, android_package);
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

Result<CacheFusion> build_fusion_from_snapshot(const CacheSnapshot& snapshot,
                                               const MapKey& key,
                                               const WorldGrid& grid,
                                               int cell_px) {
    CacheFusion out{};
    out.snapshot = snapshot;
    out.grid = grid;
    auto masks = load_btid_masks(snapshot, key, grid);
    if (!masks.ok()) return Result<CacheFusion>::failure(masks.error);
    out.layers = std::move(masks.value);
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
    auto nav = rasterize_navmesh(out.polygons, grid);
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
                                                 int cell_px) {
    auto snap = sync_read_only_snapshot(snapshot_root, key, game_path, android_package);
    if (!snap.ok()) return Result<CacheFusion>::failure(snap.error);
    return build_fusion_from_snapshot(snap.value, key, WorldGrid{}, cell_px);
}

GridData terrain_model_to_grid_data(const TerrainModel& model) {
    GridData out{};
    out.width = model.cols;
    out.height = model.rows;
    out.tile_size_px = static_cast<double>(model.cell_px);
    out.cells.assign(static_cast<std::size_t>(model.cols) * static_cast<std::size_t>(model.rows),
                     0);
    if (model.empty()) return out;
    for (int r = 0; r < model.rows; ++r) {
        for (int c = 0; c < model.cols; ++c) {
            const int cls = model.at(c, r);
            const int walk = model.walkable_at(c, r);
            const int cliff = model.cliff_at(c, r);
            GridCellKind kind = GridCellKind::Walkable;
            if (cliff != 0 || cls == static_cast<int>(TerrainClass::CliffWall)) {
                kind = GridCellKind::CliffHigh;
            } else if (cls == static_cast<int>(TerrainClass::Obstacle)) {
                kind = GridCellKind::Building;
            } else if (cls == static_cast<int>(TerrainClass::DeepOcean)) {
                kind = GridCellKind::WaterDeep;
            } else if (cls == static_cast<int>(TerrainClass::ShallowWater)) {
                kind = GridCellKind::NarrowRiver;
            } else if (cls == static_cast<int>(TerrainClass::Unknown) || walk == 0) {
                kind = GridCellKind::Blocked;
            }
            out.cells[static_cast<std::size_t>(r) * static_cast<std::size_t>(model.cols) +
                      static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(kind);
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

bool is_water_hsv(int h, int s, int v) {
    const bool shallow = h >= 82 && h <= 98 && s >= 55 && v >= 120;
    const bool deep = h >= 94 && h <= 128 && s >= 50 && v >= 25;
    return shallow || deep;
}

} // namespace

Result<PanoGridMapping> estimate_pano_grid_mapping(const ImageView& pano_bgr,
                                                   const TerrainModel& model) {
    if (pano_bgr.empty() || pano_bgr.channels() < 3 || model.empty()) {
        return Result<PanoGridMapping>::failure("pano/grid 为空，无法配准");
    }
    const Rect world_bbox = terrain_land_bbox(model);
    if (world_bbox.empty()) {
        return Result<PanoGridMapping>::failure("地形模型无陆地包围盒");
    }
    const int w = pano_bgr.width();
    const int h = pano_bgr.height();
    const int block = std::clamp(std::min(w, h) / 200, 2, 8);
    const int bw = (w + block - 1) / block;
    const int bh = (h + block - 1) / block;
    std::vector<std::pair<int, int>> land_pts;
    for (int by = 0; by < bh; ++by) {
        for (int bx = 0; bx < bw; ++bx) {
            int water = 0;
            int total = 0;
            for (int y = by * block; y < std::min(h, (by + 1) * block); ++y) {
                const std::uint8_t* row = pano_bgr.row(y);
                for (int x = bx * block; x < std::min(w, (bx + 1) * block); ++x) {
                    const std::uint8_t* p = row + static_cast<std::size_t>(x) *
                                                      static_cast<std::size_t>(pano_bgr.channels());
                    int hh = 0, ss = 0, vv = 0;
                    bgr_to_hsv_u8(p[0], p[1], p[2], hh, ss, vv);
                    if (is_water_hsv(hh, ss, vv)) ++water;
                    ++total;
                }
            }
            if (total > 0 && water * 2 < total) land_pts.emplace_back(bx, by);
        }
    }
    if (land_pts.size() < 8) {
        return Result<PanoGridMapping>::failure("pano 未识别到足够陆地像素");
    }
    std::sort(land_pts.begin(), land_pts.end());
    const std::size_t lo = land_pts.size() / 50;
    const std::size_t hi = land_pts.size() - 1 - lo;
    int px0 = land_pts[lo].first;
    int px1 = land_pts[hi].first + 1;
    std::sort(land_pts.begin(), land_pts.end(),
              [](const auto& a, const auto& b) { return a.second < b.second; });
    int py0 = land_pts[lo].second;
    int py1 = land_pts[hi].second + 1;
    px0 *= block;
    px1 = std::min(px1 * block, w);
    py0 *= block;
    py1 = std::min(py1 * block, h);
    if (px1 <= px0 || py1 <= py0) {
        return Result<PanoGridMapping>::failure("pano 陆地包围盒非法");
    }
    PanoGridMapping map{};
    map.world_land_bbox = world_bbox;
    map.pano_land_bbox = {px0, py0, px1 - px0, py1 - py0};
    // IslandMeta 约定 px = origin_px + tile * tile_size_px（单位：全景像素 / 世界格），与 full_frame_pano_grid_mapping 保持严格一致。
    map.scale_x = static_cast<double>(map.pano_land_bbox.w) / static_cast<double>(world_bbox.w);
    map.scale_y = static_cast<double>(map.pano_land_bbox.h) / static_cast<double>(world_bbox.h);
    map.tile_size_px = 0.5 * (map.scale_x + map.scale_y);
    if (!(map.tile_size_px > 1e-6) || !std::isfinite(map.tile_size_px)) {
        return Result<PanoGridMapping>::failure("pano->grid 缩放非法");
    }
    map.anisotropy = std::abs(map.scale_x - map.scale_y) / map.tile_size_px;
    map.origin_px_x = static_cast<double>(map.pano_land_bbox.x) -
                      static_cast<double>(world_bbox.x) * map.tile_size_px;
    map.origin_px_y = static_cast<double>(map.pano_land_bbox.y) -
                      static_cast<double>(world_bbox.y) * map.tile_size_px;
    map.used_land_bbox = true;
    return Result<PanoGridMapping>::success(std::move(map));
}

PanoGridMapping full_frame_pano_grid_mapping(const ImageView& pano_bgr) {
    PanoGridMapping map{};
    if (pano_bgr.empty()) return map;
    map.scale_x = static_cast<double>(pano_bgr.width()) / static_cast<double>(kWorldGridWidth);
    map.scale_y = static_cast<double>(pano_bgr.height()) / static_cast<double>(kWorldGridHeight);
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
    root.set("grid_gx_min", kWorldGridGxMin);
    root.set("grid_gz_min", kWorldGridGzMin);
    root.set("meters_per_cell", kWorldGridMetersPerCell);
    root.set("origin_gx", kWorldGridOriginGx);
    root.set("origin_gz", kWorldGridOriginGz);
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
                                        double tile_size_px,
                                        double origin_px_x,
                                        double origin_px_y,
                                        std::string_view rebuild_tier,
                                        bool terrain_only) {
    PanoGridMapping mapping{};
    mapping.tile_size_px = tile_size_px;
    mapping.origin_px_x = origin_px_x;
    mapping.origin_px_y = origin_px_y;
    const std::string json =
        terrain_stats_json(model, fusion, &mapping, rebuild_tier, terrain_only);
    return atomic_write_text(island_dir / "bpp_terrain.json", json);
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
    auto grid_saved = save_grid_bin(island_dir / "grid.bin",
                                    terrain_model_to_grid_data(fusion.model), true);
    if (!grid_saved.ok()) return grid_saved;
    auto meta_saved = save_island_meta(island_dir / "pano_meta.json", meta);
    if (!meta_saved.ok()) return meta_saved;
    auto sidecar = save_terrain_model_sidecar(
        island_dir, fusion.model, &fusion, meta.tile_size_px, 0.0, 0.0,
        rebuild_tier_name(RebuildTier::B), true);
    if (!sidecar.ok()) return sidecar;
    // 记录降级原因，便于现场排查（不参与 Kotlin schema）。
    if (!reason.empty()) {
        JsonValue why = JsonValue::object();
        why.set("reason", std::string(reason));
        why.set("terrain_only", true);
        why.set("rebuild_tier", std::string(rebuild_tier_name(RebuildTier::B)));
        (void)atomic_write_text(island_dir / "bpp_terrain_only.json", why.dump());
    }
    return Result<bool>::success(true);
}

} // namespace petit::nav::bpp
