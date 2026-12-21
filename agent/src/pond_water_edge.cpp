#include "pond_water_edge.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <queue>
#include <vector>

namespace petit {
namespace {

constexpr int kDownscale = 4;
constexpr int kMinRibbonPx720 = 120;
constexpr double kPi = std::numbers::pi;

std::string to_lower_ascii(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (const char ch : raw) {
        if (!std::isspace(static_cast<unsigned char>(ch))) {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
    }
    return out;
}

// 仅裁切四角 HUD 覆盖区，不挖空角色躯干（水岸带来自水域掩膜，脚下连续无盲区）。
void mask_hud_corners_inplace(Image& mask) {
    const int w = mask.width();
    const int h = mask.height();
    if (w <= 0 || h <= 0) return;
    const int tl_h = std::clamp(static_cast<int>(std::lround(h * 115.0 / 720.0)), 0, h);
    const int tl_w = std::clamp(static_cast<int>(std::lround(w * 190.0 / 1280.0)), 0, w);
    const int tr_h = std::clamp(static_cast<int>(std::lround(h * 110.0 / 720.0)), 0, h);
    const int tr_x = std::clamp(static_cast<int>(std::lround(w * 0.58)), 0, w);
    const int br_y = std::clamp(static_cast<int>(std::lround(h * 0.72)), 0, h);
    const int br_x = std::clamp(static_cast<int>(std::lround(w * 0.86)), 0, w);
    const int bl_y = std::clamp(static_cast<int>(std::lround(h * 0.85)), 0, h);
    const int bl_w = std::clamp(static_cast<int>(std::lround(w * 0.17)), 0, w);

    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = mask.row(y);
        if (y < tl_h) std::fill(row, row + tl_w, std::uint8_t{0});
        if (y < tr_h) std::fill(row + tr_x, row + w, std::uint8_t{0});
        if (y >= br_y) std::fill(row + br_x, row + w, std::uint8_t{0});
        if (y >= bl_y) std::fill(row, row + bl_w, std::uint8_t{0});
    }
}

// 两遍 3x3 倒角近似欧氏距离变换（1.0 / 1.4142），在 320x180 网格上 < 0.3ms。
std::vector<float> chamfer_distance_to_zero(const ImageView& binary) {
    const int w = binary.width();
    const int h = binary.height();
    constexpr float kInf = 1e6f;
    constexpr float kDiag = 1.41421356f;
    std::vector<float> dist(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), kInf);
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = binary.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
        for (int x = 0; x < w; ++x) {
            if (row[x] == 0) {
                dist[off + static_cast<std::size_t>(x)] = 0.0f;
            }
        }
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float d = dist[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
            if (d == 0.0f) continue;
            if (x > 0) d = std::min(d, dist[static_cast<std::size_t>(y) * w + (x - 1)] + 1.0f);
            if (y > 0) {
                d = std::min(d, dist[static_cast<std::size_t>(y - 1) * w + x] + 1.0f);
                if (x > 0) d = std::min(d, dist[static_cast<std::size_t>(y - 1) * w + (x - 1)] + kDiag);
                if (x + 1 < w) d = std::min(d, dist[static_cast<std::size_t>(y - 1) * w + (x + 1)] + kDiag);
            }
            dist[static_cast<std::size_t>(y) * w + x] = d;
        }
    }
    for (int y = h - 1; y >= 0; --y) {
        for (int x = w - 1; x >= 0; --x) {
            float d = dist[static_cast<std::size_t>(y) * w + x];
            if (d == 0.0f) continue;
            if (x + 1 < w) d = std::min(d, dist[static_cast<std::size_t>(y) * w + (x + 1)] + 1.0f);
            if (y + 1 < h) {
                d = std::min(d, dist[static_cast<std::size_t>(y + 1) * w + x] + 1.0f);
                if (x + 1 < w) d = std::min(d, dist[static_cast<std::size_t>(y + 1) * w + (x + 1)] + kDiag);
                if (x > 0) d = std::min(d, dist[static_cast<std::size_t>(y + 1) * w + (x - 1)] + kDiag);
            }
            dist[static_cast<std::size_t>(y) * w + x] = d;
        }
    }
    return dist;
}

double water_fraction_at(const ImageView& water_mask, Size frame_size, double x, double y, int win = 2) {
    if (water_mask.empty() || frame_size.width <= 0 || frame_size.height <= 0) return -1.0;
    const double sx = static_cast<double>(water_mask.width()) / static_cast<double>(frame_size.width);
    const double sy = static_cast<double>(water_mask.height()) / static_cast<double>(frame_size.height);
    const int ix = static_cast<int>(std::lround(x * sx));
    const int iy = static_cast<int>(std::lround(y * sy));
    if (ix < win || iy < win || ix >= water_mask.width() - win || iy >= water_mask.height() - win) {
        return -1.0;
    }
    int hits = 0;
    int total = 0;
    for (int yy = iy - win; yy <= iy + win; ++yy) {
        const std::uint8_t* row = water_mask.row(yy);
        for (int xx = ix - win; xx <= ix + win; ++xx) {
            ++total;
            if (row[xx] != 0) ++hits;
        }
    }
    return total > 0 ? static_cast<double>(hits) / static_cast<double>(total) : -1.0;
}

bool segment_crosses_water(const ImageView& water_mask,
                           Size frame_size,
                           Point a,
                           Point b,
                           int samples = 24,
                           double min_ratio = 0.32) {
    if (water_mask.empty()) return false;
    const double dist = std::hypot(static_cast<double>(b.x - a.x), static_cast<double>(b.y - a.y));
    if (dist < 24.0) return false;
    int hits = 0;
    int total = 0;
    for (int i = 0; i <= samples; ++i) {
        const double t = 0.16 + (0.86 - 0.16) * (static_cast<double>(i) / static_cast<double>(samples));
        const double x = static_cast<double>(a.x) + static_cast<double>(b.x - a.x) * t;
        const double y = static_cast<double>(a.y) + static_cast<double>(b.y - a.y) * t;
        const double val = water_fraction_at(water_mask, frame_size, x, y, 1);
        if (val < 0.0) continue;
        ++total;
        if (val >= 0.5) ++hits;
    }
    return total >= 4 && (static_cast<double>(hits) / static_cast<double>(total)) >= min_ratio;
}

struct CompInfo {
    int label = 0;
    int area = 0;
    int min_x = 0;
    int max_x = 0;
    int min_y = 0;
    int max_y = 0;
    double mean_x = 0.0;
    int seed_x = 0;
    int seed_y = 0;
    double dmin_px = 0.0;
    double score = 0.0;
};

// 8-邻域连通域标记（返回 labels 数组及各连通域信息）。
std::vector<int> label_components_8(const ImageView& mask, int& out_num_labels) {
    const int w = mask.width();
    const int h = mask.height();
    std::vector<int> labels(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    int cur = 0;
    std::vector<std::pair<int, int>> stack;
    stack.reserve(256);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * w + x;
            if (mask.row(y)[x] == 0 || labels[idx] != 0) continue;
            ++cur;
            labels[idx] = cur;
            stack.clear();
            stack.emplace_back(x, y);
            while (!stack.empty()) {
                const auto [cx, cy] = stack.back();
                stack.pop_back();
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = cy + dy;
                    if (ny < 0 || ny >= h) continue;
                    const std::uint8_t* nrow = mask.row(ny);
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = cx + dx;
                        if (nx < 0 || nx >= w) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny) * w + nx;
                        if (nrow[nx] != 0 && labels[nidx] == 0) {
                            labels[nidx] = cur;
                            stack.emplace_back(nx, ny);
                        }
                    }
                }
            }
        }
    }
    out_num_labels = cur;
    return labels;
}

// 单源 8-邻域测地线 BFS（单位：小图格点），返回每个像素距离与最大距离。
std::vector<float> geodesic_bfs(const std::vector<int>& labels,
                                int w,
                                int h,
                                int target_label,
                                int sx,
                                int sy,
                                float& out_max_d) {
    std::vector<float> dist(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), -1.0f);
    out_max_d = 0.0f;
    if (sx < 0 || sx >= w || sy < 0 || sy >= h) return dist;
    const std::size_t sidx = static_cast<std::size_t>(sy) * w + sx;
    if (labels[sidx] != target_label) return dist;

    struct Node {
        float d;
        int x;
        int y;
        bool operator>(const Node& o) const noexcept { return d > o.d; }
    };
    std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
    dist[sidx] = 0.0f;
    pq.push({0.0f, sx, sy});
    static constexpr int kDx[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    static constexpr int kDy[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    static constexpr float kCost[8] = {1.0f, 1.0f, 1.0f, 1.0f, 1.41421356f, 1.41421356f, 1.41421356f, 1.41421356f};
    while (!pq.empty()) {
        const Node top = pq.top();
        pq.pop();
        const std::size_t idx = static_cast<std::size_t>(top.y) * w + top.x;
        if (top.d > dist[idx] + 1e-4f) continue;
        if (top.d > out_max_d) out_max_d = top.d;
        for (int k = 0; k < 8; ++k) {
            const int nx = top.x + kDx[k];
            const int ny = top.y + kDy[k];
            if (nx < 0 || nx >= w || ny < 0 || ny >= h) continue;
            const std::size_t nidx = static_cast<std::size_t>(ny) * w + nx;
            if (labels[nidx] != target_label) continue;
            const float nd = top.d + kCost[k];
            if (dist[nidx] < 0.0f || nd < dist[nidx]) {
                dist[nidx] = nd;
                pq.push({nd, nx, ny});
            }
        }
    }
    return dist;
}

// 在测地线距离场上采样 target_cells 前沿质心（返回原图坐标）。
Point sample_frontier(const std::vector<float>& dist,
                      int w,
                      int h,
                      float max_d,
                      float target_cells,
                      int scale) {
    const float desired = std::min(target_cells, max_d);
    const float band = std::max(1.5f, desired * 0.18f);
    double sum_x = 0.0;
    double sum_y = 0.0;
    int count = 0;
    for (int y = 0; y < h; ++y) {
        const std::size_t off = static_cast<std::size_t>(y) * w;
        for (int x = 0; x < w; ++x) {
            const float d = dist[off + x];
            if (d >= 0.0f && std::abs(d - desired) <= band) {
                sum_x += static_cast<double>(x * scale);
                sum_y += static_cast<double>(y * scale);
                ++count;
            }
        }
    }
    if (count == 0) {
        float best_diff = std::numeric_limits<float>::infinity();
        int bx = 0;
        int by = 0;
        for (int y = 0; y < h; ++y) {
            const std::size_t off = static_cast<std::size_t>(y) * w;
            for (int x = 0; x < w; ++x) {
                const float d = dist[off + x];
                if (d >= 0.0f) {
                    const float diff = std::abs(d - desired);
                    if (diff < best_diff) {
                        best_diff = diff;
                        bx = x;
                        by = y;
                    }
                }
            }
        }
        return Point{bx * scale, by * scale};
    }
    return Point{
        static_cast<int>(std::lround(sum_x / static_cast<double>(count))),
        static_cast<int>(std::lround(sum_y / static_cast<double>(count))),
    };
}

}  // namespace

std::string normalize_pond_patrol_source(std::string_view raw) {
    const std::string lower = to_lower_ascii(raw);
    if (lower.empty() || lower == "white_line" || lower == "whiteline" || lower == "official") {
        return "white_line";
    }
    if (lower == "white_line_legacy" || lower == "whitelinelegacy" || lower == "legacy_white_line") {
        return "white_line_legacy";
    }
    if (lower == "water_edge" || lower == "wateredge") {
        return "water_edge";
    }
    if (lower == "inner_bank" || lower == "innerbank") {
        return "inner_bank";
    }
    return {};
}

Image build_water_edge_ribbon(Size frame_size,
                              const ImageView& water_mask,
                              double standoff_px_720,
                              double band_half_px_720) {
    if (water_mask.empty() || water_mask.channels() != 1 || frame_size.width <= 0 || frame_size.height <= 0) {
        return {};
    }
    const int w = frame_size.width;
    const int h = frame_size.height;
    const double area_ratio = (static_cast<double>(w) * static_cast<double>(h)) / (1280.0 * 720.0);
    const int min_water_px = std::max(1, static_cast<int>(std::lround(kWaterEdgeMinWaterPx720 * area_ratio)));
    const double scale_px = std::max(0.25, static_cast<double>(h) / 720.0);

    const int sw = std::max(1, w / kDownscale);
    const int sh = std::max(1, h / kDownscale);
    Image small = (water_mask.width() == sw && water_mask.height() == sh)
                      ? Image::from_view(water_mask)
                      : resize(water_mask, sw, sh, InterpMode::Nearest);
    for (int y = 0; y < sh; ++y) {
        std::uint8_t* row = small.row(y);
        for (int x = 0; x < sw; ++x) {
            row[x] = (row[x] >= 128) ? std::uint8_t{255} : std::uint8_t{0};
        }
    }

    const Image k3 = make_ellipse_kernel(3, 3);
    const Image k5 = make_ellipse_kernel(5, 5);
    Image water_u8 = dilate_binary(erode_binary(small.view(), k3.view()).view(), k3.view());
    water_u8 = erode_binary(dilate_binary(water_u8.view(), k5.view()).view(), k5.view());
    if (count_nonzero(water_u8.view()) * kDownscale * kDownscale < min_water_px) {
        return {};
    }

    Image land_u8(sw, sh, 1);
    for (int y = 0; y < sh; ++y) {
        const std::uint8_t* wrow = water_u8.row(y);
        std::uint8_t* lrow = land_u8.row(y);
        for (int x = 0; x < sw; ++x) {
            lrow[x] = (wrow[x] == 0) ? std::uint8_t{255} : std::uint8_t{0};
        }
    }

    const std::vector<float> dist_cells = chamfer_distance_to_zero(land_u8.view());
    const float lo = static_cast<float>(std::max(0.0, (standoff_px_720 - band_half_px_720) * scale_px));
    const float hi = static_cast<float>((standoff_px_720 + band_half_px_720) * scale_px);

    Image band(sw, sh, 1);
    for (int y = 0; y < sh; ++y) {
        const std::uint8_t* lrow = land_u8.row(y);
        std::uint8_t* brow = band.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * sw;
        for (int x = 0; x < sw; ++x) {
            const float dpx = dist_cells[off + x] * static_cast<float>(kDownscale);
            brow[x] = (lrow[x] != 0 && dpx >= lo && dpx <= hi) ? std::uint8_t{255} : std::uint8_t{0};
        }
    }
    band = erode_binary(dilate_binary(band.view(), k3.view()).view(), k3.view());

    int num_lbl = 0;
    const std::vector<int> labels = label_components_8(band.view(), num_lbl);
    if (num_lbl <= 0) return {};
    std::vector<int> areas(static_cast<std::size_t>(num_lbl + 1), 0);
    for (const int lbl : labels) {
        if (lbl > 0) ++areas[static_cast<std::size_t>(lbl)];
    }
    Image keep(sw, sh, 1);
    int kept_px = 0;
    for (int y = 0; y < sh; ++y) {
        std::uint8_t* krow = keep.row(y);
        const std::size_t off = static_cast<std::size_t>(y) * sw;
        for (int x = 0; x < sw; ++x) {
            const int lbl = labels[off + x];
            if (lbl > 0 && areas[static_cast<std::size_t>(lbl)] >= 10) {
                krow[x] = 255;
                ++kept_px;
            } else {
                krow[x] = 0;
            }
        }
    }
    if (kept_px < 8) return {};
    return resize(keep.view(), w, h, InterpMode::Nearest);
}

int detect_water_side(const ImageView& water_mask,
                      Size frame_size,
                      Point feet,
                      double heading_rad,
                      double standoff_px_720) {
    if (water_mask.empty() || frame_size.width <= 0 || frame_size.height <= 0) return 0;
    const double s = std::max(0.25, static_cast<double>(frame_size.height) / 720.0);
    const double ux = std::cos(heading_rad);
    const double uy = std::sin(heading_rad);
    // 屏幕坐标系 (+X 向右, +Y 向下)：前向为 (ux, uy)，右侧法向为 (-uy, ux)。
    const double rx = -uy;
    const double ry = ux;
    static constexpr double kAlongs[3] = {0.0, 45.0, 90.0};
    const double lats[3] = {
        (standoff_px_720 + 55.0) * s,
        (standoff_px_720 + 100.0) * s,
        (standoff_px_720 + 150.0) * s,
    };

    auto side_score = [&](double sign) -> double {
        double sum = 0.0;
        int cnt = 0;
        for (const double a : kAlongs) {
            const double d = a * s;
            for (const double lat : lats) {
                const double x = static_cast<double>(feet.x) + ux * d + sign * rx * lat;
                const double y = static_cast<double>(feet.y) + uy * d + sign * ry * lat;
                const double val = water_fraction_at(water_mask, frame_size, x, y, 2);
                if (val >= 0.0) {
                    sum += val;
                    ++cnt;
                }
            }
        }
        return cnt > 0 ? sum / static_cast<double>(cnt) : 0.0;
    };

    const double left = side_score(-1.0);
    const double right = side_score(1.0);
    if (left >= 0.25 && left >= right + 0.18) return -1;
    if (right >= 0.25 && right >= left + 0.18) return 1;
    return 0;
}

WaterEdgePlanResult observe_water_edge_route(const ImageView& frame,
                                             const ImageView& water_mask,
                                             const CoordMapper& mapper,
                                             double heading,
                                             int& locked_water_side,
                                             int preferred_side_sign) {
    WaterEdgePlanResult out;
    out.observation.status = RouteStatus::Lost;
    out.observation.heading = heading;
    out.observation.angle = heading;
    if (frame.empty()) {
        out.fallback_reason = "empty_frame";
        return out;
    }
    const Size fsz{frame.width(), frame.height()};
    const double s = std::max(0.25, mapper.scale());
    const Point feet = route_feet(mapper);
    out.observation.feet = feet;

    if (water_mask.empty()) {
        out.fallback_reason = "water_mask_missing";
        return out;
    }

    Image ribbon_full = build_water_edge_ribbon(fsz, water_mask);
    if (ribbon_full.empty()) {
        out.fallback_reason = "water_area_insufficient";
        return out;
    }
    mask_hud_corners_inplace(ribbon_full);
    const int min_ribbon_px = std::max(1, static_cast<int>(std::lround(kMinRibbonPx720 * s * s)));
    if (count_nonzero(ribbon_full.view()) < min_ribbon_px) {
        out.fallback_reason = "ribbon_too_small";
        return out;
    }

    const int sw = std::max(1, fsz.width / kDownscale);
    const int sh = std::max(1, fsz.height / kDownscale);
    Image small = resize(ribbon_full.view(), sw, sh, InterpMode::Nearest);
    const Image k5 = make_ellipse_kernel(5, 5);
    Image ribbon = erode_binary(dilate_binary(small.view(), k5.view()).view(), k5.view());

    // 仅保留前方半平面（沿当前 heading 方向投影 >= -24px）的岸线连通域，防止向身后回拉。
    const double ux = std::cos(heading);
    const double uy = std::sin(heading);
    const double rx = -uy;
    const double ry = ux;
    Image fwd = ribbon.clone();
    const double rear_cut_px = -24.0 * s;
    for (int y = 0; y < sh; ++y) {
        std::uint8_t* row = fwd.row(y);
        const double dy = static_cast<double>(y * kDownscale - feet.y);
        for (int x = 0; x < sw; ++x) {
            if (row[x] == 0) continue;
            const double dx = static_cast<double>(x * kDownscale - feet.x);
            if (dx * ux + dy * uy < rear_cut_px) {
                row[x] = 0;
            }
        }
    }

    int num_lbl = 0;
    const std::vector<int> labels = label_components_8(fwd.view(), num_lbl);
    std::vector<CompInfo> comps(static_cast<std::size_t>(num_lbl + 1));
    for (int i = 1; i <= num_lbl; ++i) {
        comps[static_cast<std::size_t>(i)].label = i;
        comps[static_cast<std::size_t>(i)].min_x = sw;
        comps[static_cast<std::size_t>(i)].min_y = sh;
        comps[static_cast<std::size_t>(i)].dmin_px = std::numeric_limits<double>::infinity();
    }
    const double anchor_x = static_cast<double>(feet.x) + ux * (24.0 * s);
    const double anchor_y = static_cast<double>(feet.y) + uy * (24.0 * s);
    for (int y = 0; y < sh; ++y) {
        const std::size_t off = static_cast<std::size_t>(y) * sw;
        for (int x = 0; x < sw; ++x) {
            const int lbl = labels[off + x];
            if (lbl <= 0) continue;
            auto& c = comps[static_cast<std::size_t>(lbl)];
            ++c.area;
            c.min_x = std::min(c.min_x, x);
            c.max_x = std::max(c.max_x, x);
            c.min_y = std::min(c.min_y, y);
            c.max_y = std::max(c.max_y, y);
            c.mean_x += static_cast<double>(x);
            const double d = std::hypot(static_cast<double>(x * kDownscale) - anchor_x,
                                        static_cast<double>(y * kDownscale) - anchor_y);
            if (d < c.dmin_px) {
                c.dmin_px = d;
                c.seed_x = x;
                c.seed_y = y;
            }
        }
    }

    const double max_attach_px = kWaterEdgeMaxAttachDistPx720 * s;
    std::vector<CompInfo> candidates;
    for (int i = 1; i <= num_lbl; ++i) {
        auto& c = comps[static_cast<std::size_t>(i)];
        if (c.area < 6) continue;
        const double span = std::hypot(static_cast<double>(c.max_x - c.min_x + 1),
                                       static_cast<double>(c.max_y - c.min_y + 1)) * kDownscale;
        if (span < 36.0 * s || c.dmin_px > max_attach_px) continue;
        const Point seed_full{c.seed_x * kDownscale, c.seed_y * kDownscale};
        if (segment_crosses_water(water_mask, fsz, feet, seed_full)) continue;
        c.mean_x /= static_cast<double>(c.area);
        c.score = c.dmin_px + (span < 100.0 * s ? 120.0 * s : 0.0);
        if (preferred_side_sign != 0) {
            const double seed_lat = (static_cast<double>(seed_full.x - feet.x) * rx +
                                     static_cast<double>(seed_full.y - feet.y) * ry);
            if (seed_lat * static_cast<double>(preferred_side_sign) < -18.0 * s) {
                c.score += 95.0 * s;
            }
        }
        candidates.push_back(c);
    }
    std::sort(candidates.begin(), candidates.end(), [](const CompInfo& a, const CompInfo& b) {
        if (a.score != b.score) return a.score < b.score;
        return a.dmin_px < b.dmin_px;
    });

    const double min_reach_px = 110.0 * s;
    const CompInfo* best_comp = nullptr;
    std::vector<float> best_dist;
    float best_max_d = 0.0f;
    const std::size_t eval_limit = std::min<std::size_t>(candidates.size(), 6);
    for (std::size_t i = 0; i < eval_limit; ++i) {
        float max_d = 0.0f;
        auto dist_map = geodesic_bfs(labels, sw, sh, candidates[i].label,
                                     candidates[i].seed_x, candidates[i].seed_y, max_d);
        if (static_cast<double>(max_d) * kDownscale >= min_reach_px) {
            best_comp = &candidates[i];
            best_dist = std::move(dist_map);
            best_max_d = max_d;
            break;
        }
    }

    if (best_comp == nullptr) {
        if (locked_water_side == -1 || locked_water_side == 1) {
            const int turn_sign = -locked_water_side;
            const double delta_rad = static_cast<double>(turn_sign) * kWaterEdgeSearchTurnDeg * kPi / 180.0;
            out.search_turn = true;
            out.observation.status = RouteStatus::Follow;
            out.observation.angle = std::remainder(heading + delta_rad, 2.0 * kPi);
            out.observation.heading = heading;
            out.observation.bend = true;
            out.observation.mask = std::move(ribbon_full);
            out.observation.nearest = feet;
            return out;
        }
        out.fallback_reason = "no_forward_shore_ribbon";
        return out;
    }

    const float near_cells = static_cast<float>(std::max(10.0, kWaterEdgeLookaheadPx720 * s) / kDownscale);
    const float far_cells = static_cast<float>(std::max(24.0, kWaterEdgePreviewPx720 * s) / kDownscale);
    const Point target = sample_frontier(best_dist, sw, sh, best_max_d, near_cells, kDownscale);
    const Point preview = sample_frontier(best_dist, sw, sh, best_max_d, far_cells, kDownscale);
    const double near_ang = std::atan2(static_cast<double>(target.y - feet.y),
                                       static_cast<double>(target.x - feet.x));
    const double far_ang = std::atan2(static_cast<double>(preview.y - feet.y),
                                      static_cast<double>(preview.x - feet.x));

    const int planned_side = detect_water_side(water_mask, fsz, feet, far_ang);
    out.detected_water_side = planned_side;
    if (locked_water_side == 0 && (planned_side == -1 || planned_side == 1)) {
        locked_water_side = planned_side;
    } else if ((locked_water_side == -1 || locked_water_side == 1) && planned_side == -locked_water_side) {
        const int turn_sign = -locked_water_side;
        out.u_turn_reverse = true;
        out.observation.status = RouteStatus::Follow;
        out.observation.angle = std::remainder(heading + static_cast<double>(turn_sign) * (176.0 * kPi / 180.0), 2.0 * kPi);
        out.observation.heading = heading;
        out.observation.bend = true;
        out.observation.mask = std::move(ribbon_full);
        out.observation.nearest = Point{best_comp->seed_x * kDownscale, best_comp->seed_y * kDownscale};
        return out;
    }

    const double near_bearing_deg = std::abs(std::remainder(near_ang - heading, 2.0 * kPi)) * 180.0 / kPi;
    const double far_bearing_deg = std::abs(std::remainder(far_ang - heading, 2.0 * kPi)) * 180.0 / kPi;
    out.observation.status = RouteStatus::Follow;
    out.observation.angle = near_ang;
    out.observation.heading = heading;
    out.observation.bend = (near_bearing_deg >= 26.0 || far_bearing_deg >= 38.0);
    out.observation.nearest = Point{best_comp->seed_x * kDownscale, best_comp->seed_y * kDownscale};
    out.dist_to_line_px = std::max(0.0, best_comp->dmin_px - kWaterEdgeBandHalfPx720 * s);
    out.observation.mask = std::move(ribbon_full);
    return out;
}

}  // namespace petit
