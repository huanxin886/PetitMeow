// BPP 地图重建基础解析与几何原语：基础类型方法、路径/命名规范化、最小二乘平面拟合、
// OpenCV 风格多边形光栅化与形态学连通域，以及 BTID/NVDB 二进制解析与文件读取。
#include "bpp_map_rebuild_internal.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "petit/common/io/atomic_file.hpp"
#include "petit/common/io/binary_le.hpp"
#include "petit/common/math/checked.hpp"
#include "petit/common/text/ascii_str.hpp"

namespace petit::nav::bpp {

namespace {

namespace fs = std::filesystem;
using namespace detail;

using petit::common::checked_add;
using petit::common::checked_mul;
using petit::common::read_le16;
using petit::common::read_le32;
using petit::common::read_le_f32;
using petit::common::read_le_i16;
using petit::common::read_le_i32;

// --------------------------- OpenCV fillPoly port ---------------------------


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

} // namespace

namespace detail {

int round_csharp(double v) {
    return static_cast<int>(std::nearbyint(v));
}

std::string path_key(const fs::path& p) {
    std::error_code ec;
    fs::path abs = fs::absolute(p, ec);
    if (ec) abs = p;
    std::string s = abs.lexically_normal().generic_string();
#ifdef _WIN32
    s = ::petit::common::to_lower_ascii(s);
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

} // namespace detail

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
        std::size_t hdr_end = 0;
        if (!checked_add(offset, 24u, hdr_end) || hdr_end > data.size()) {
            return Result<std::vector<BtidCell>>::failure("BTID region 头部截断");
        }
        const std::uint32_t count = read_le32(data.data() + offset + 20);
        offset = hdr_end;
        std::size_t byte_len = 0;
        std::size_t end_off = 0;
        if (!checked_mul(static_cast<std::size_t>(count), 4u, byte_len) ||
            !checked_add(offset, byte_len, end_off) ||
            end_off > data.size()) {
            return Result<std::vector<BtidCell>>::failure("BTID region 单元截断");
        }
        cells.reserve(cells.size() + count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint8_t* p = data.data() + offset + static_cast<std::size_t>(i) * 4u;
            BtidCell cell{};
            cell.gx = read_le_i16(p);
            cell.gz = read_le_i16(p + 2);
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
            const std::int32_t tile_version = read_le_i32(data.data() + start + 4);
            if (tile_version != kNvdbTileVersion) {
                return Result<std::vector<NavPolygon>>::failure(
                    "不支持的 navmesh tile version: " + std::to_string(tile_version));
            }
            const std::int32_t n_poly = read_le_i32(data.data() + start + 20);
            const std::int32_t n_vert = read_le_i32(data.data() + start + 24);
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
                verts[static_cast<std::size_t>(v)] = {read_le_f32(p), read_le_f32(p + 4),
                                                      read_le_f32(p + 8)};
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
        return Result<std::vector<std::uint8_t>>::failure(
            "无法打开文件：" + petit::common::file_error_reason(err));
    }
    errno = 0;
    const auto sz = ifs.tellg();
    if (sz < 0) {
        return Result<std::vector<std::uint8_t>>::failure(
            "获取文件大小失败：" + petit::common::file_error_reason(errno));
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (!buf.empty()) {
        errno = 0;
        ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        if (!ifs) {
            return Result<std::vector<std::uint8_t>>::failure(
                "读取文件截断：" + petit::common::file_error_reason(errno));
        }
    }
    return Result<std::vector<std::uint8_t>>::success(std::move(buf));
}

} // namespace petit::nav::bpp
