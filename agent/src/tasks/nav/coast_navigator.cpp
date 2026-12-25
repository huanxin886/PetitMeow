#include "petit/nav/nav_session.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <queue>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/input/input_guards.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/nav/spot_tour_planner.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "../task_internal.hpp"

namespace petit::nav {

namespace {

constexpr double kArrivalRadiusTiles = 0.85;
constexpr double kCoastArrivedOceanRatio = 0.14;
constexpr double kHorizonOceanRatioThresh = 0.08;
constexpr double kSurfExtendMinOceanRatio = 0.02;
constexpr double kAheadCorridorWaterStopThresh = 0.22;
constexpr int kDx4[4] = {1, -1, 0, 0};
constexpr int kDy4[4] = {0, 0, 1, -1};
constexpr int kDx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
constexpr int kDy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};

// 提取外海 WaterDeep 掩膜：
// 先对 WaterDeep 做 3x3 形态学腐蚀（仅保留宽度 >= 3 格的开阔外海核，掐断 1~2 格宽内陆河入海口，
// 防止外海泛洪沿河口倒灌进内陆环河导致岸格误选河岸），再从栅格外缘 4-连通泛洪外海核，
// 最后在 WaterDeep 内 8-邻域外扩 1 格还原真实外海海岸线；若微小合成图无 3x3 外海核则平滑回退常规边界泛洪。
std::vector<std::uint8_t> compute_outer_ocean_mask(const WeightedTraversableGrid& grid, bool* out_any = nullptr) {
    const int w = grid.width();
    const int h = grid.height();
    const std::size_t n = static_cast<std::size_t>(std::max(0, w * h));
    std::vector<std::uint8_t> outer(n, 0);
    if (w <= 0 || h <= 0) {
        if (out_any) *out_any = false;
        return outer;
    }

    auto is_ocean_or_outer_void = [&](int gx, int gy) noexcept -> bool {
        if (gx < 0 || gy < 0 || gx >= w || gy >= h) return true;
        const GridCellKind k = grid.cell_kind(gx, gy);
        return k == GridCellKind::WaterDeep || k == GridCellKind::Blocked;
    };

    // 1. 形态学腐蚀求开阔外海核：完整岛图优先尝试 5x5 腐蚀（掐断 3~4 格宽东侧内陆河入海口），
    //    若核为空则平滑降级 3x3 腐蚀（兼容中等/合成栅格）。
    auto build_outer_with_radius = [&](int radius) -> bool {
        std::vector<std::uint8_t> core(n, 0);
        for (int gy = 0; gy < h; ++gy) {
            for (int gx = 0; gx < w; ++gx) {
                if (grid.cell_kind(gx, gy) != GridCellKind::WaterDeep) continue;
                bool all_open = true;
                for (int dy = -radius; dy <= radius && all_open; ++dy) {
                    for (int dx = -radius; dx <= radius; ++dx) {
                        if (!is_ocean_or_outer_void(gx + dx, gy + dy)) {
                            all_open = false;
                            break;
                        }
                    }
                }
                if (all_open) {
                    core[static_cast<std::size_t>(gy * w + gx)] = 1;
                }
            }
        }

        std::vector<std::uint8_t> core_outer(n, 0);
        std::queue<Point> q;
        auto push_core = [&](int gx, int gy) {
            if (gx < 0 || gy < 0 || gx >= w || gy >= h) return;
            const auto idx = static_cast<std::size_t>(gy * w + gx);
            if (core_outer[idx] == 0 && core[idx] != 0) {
                core_outer[idx] = 1;
                q.push({gx, gy});
            }
        };
        const int margin = std::min(3, std::max(1, std::min(w, h) / 6));
        for (int gy = 0; gy < h; ++gy) {
            for (int gx = 0; gx < w; ++gx) {
                if (gx < margin || gx >= w - margin || gy < margin || gy >= h - margin) {
                    push_core(gx, gy);
                }
            }
        }
        while (!q.empty()) {
            const Point p = q.front();
            q.pop();
            for (int d = 0; d < 4; ++d) {
                push_core(p.x + kDx4[d], p.y + kDy4[d]);
            }
        }

        // 在 WaterDeep 内做 radius 步 8-邻域外扩还原真实外海海岸线（绝不深入窄河口）。
        std::vector<std::uint8_t> cur = core_outer;
        for (int step = 0; step < radius; ++step) {
            std::vector<std::uint8_t> nxt = cur;
            for (int gy = 0; gy < h; ++gy) {
                for (int gx = 0; gx < w; ++gx) {
                    const auto idx = static_cast<std::size_t>(gy * w + gx);
                    if (cur[idx] != 0 || grid.cell_kind(gx, gy) != GridCellKind::WaterDeep) continue;
                    for (int d = 0; d < 8; ++d) {
                        const int nx = gx + kDx8[d];
                        const int ny = gy + kDy8[d];
                        if (nx >= 0 && ny >= 0 && nx < w && ny < h &&
                            cur[static_cast<std::size_t>(ny * w + nx)] != 0) {
                            nxt[idx] = 1;
                            break;
                        }
                    }
                }
            }
            cur = std::move(nxt);
        }
        bool any_found = false;
        for (std::size_t i = 0; i < n; ++i) {
            if (cur[i] != 0) {
                outer[i] = 1;
                any_found = true;
            }
        }
        return any_found;
    };

    bool any = false;
    if (w >= 32 && h >= 24) {
        any = build_outer_with_radius(2);
    }
    if (!any) {
        any = build_outer_with_radius(1);
    }

    // 4. 兜底：若极小合成测试栅格海边仅 1~2 格宽导致 core_outer 为空，退回传统边界 4-连通泛洪。
    if (!any) {
        std::queue<Point> q;
        auto push_if_water = [&](int gx, int gy) {
            const auto idx = static_cast<std::size_t>(gy * w + gx);
            if (outer[idx] == 0 && grid.cell_kind(gx, gy) == GridCellKind::WaterDeep) {
                outer[idx] = 1;
                q.push({gx, gy});
            }
        };
        for (int gx = 0; gx < w; ++gx) {
            push_if_water(gx, 0);
            push_if_water(gx, h - 1);
        }
        for (int gy = 0; gy < h; ++gy) {
            push_if_water(0, gy);
            push_if_water(w - 1, gy);
        }
        any = !q.empty();
        while (!q.empty()) {
            const Point p = q.front();
            q.pop();
            for (int d = 0; d < 4; ++d) {
                const int nx = p.x + kDx4[d];
                const int ny = p.y + kDy4[d];
                if (nx >= 0 && ny >= 0 && nx < w && ny < h) {
                    push_if_water(nx, ny);
                }
            }
        }
    }

    if (out_any) *out_any = any;
    return outer;
}

std::pair<bool, bool> check_adj_outer_ocean(const WeightedTraversableGrid& grid,
                                            const std::vector<std::uint8_t>& outer,
                                            int gx,
                                            int gy) {
    const int w = grid.width();
    return grid_detail::check_grid_neighbor_adj(grid, gx, gy, [&](int nx, int ny) {
        return outer[static_cast<std::size_t>(ny * w + nx)] != 0;
    });
}

int count_unwalkable_neighbors8(const WeightedTraversableGrid& grid, int gx, int gy) {
    int count = 0;
    for (int d = 0; d < 8; ++d) {
        if (!grid.is_walkable(gx + kDx8[d], gy + kDy8[d])) ++count;
    }
    return count;
}

std::vector<TileCoord> subsample_chain_with_stride(const std::vector<TileCoord>& ordered,
                                                   int stride_tiles,
                                                   int max_points) {
    if (ordered.empty() || max_points <= 0) return {};
    const double min_sep = static_cast<double>(std::max(1, stride_tiles));
    std::vector<TileCoord> filtered;
    filtered.reserve(ordered.size());
    for (const auto& t : ordered) {
        if (filtered.empty() ||
            std::hypot(t.center_x() - filtered.back().center_x(),
                       t.center_y() - filtered.back().center_y()) >= min_sep) {
            filtered.push_back(t);
        }
    }
    if (filtered.empty()) filtered.push_back(ordered.front());

    const auto limit = static_cast<std::size_t>(max_points);
    if (filtered.size() <= limit) return filtered;
    if (limit == 1u) return {filtered.front()};
    std::vector<TileCoord> out;
    out.reserve(limit);
    const double step = static_cast<double>(filtered.size() - 1u) / static_cast<double>(limit - 1u);
    for (std::size_t i = 0; i < limit; ++i) {
        out.push_back(filtered[std::min(static_cast<std::size_t>(std::lround(step * static_cast<double>(i))),
                                        filtered.size() - 1u)]);
    }
    return out;
}

// 平滑水平转镜 delta_deg（正值顺时针右转），同步更新 NavSession（若已激活）。
void turn_camera_smooth(TaskContext& ctx,
                        VirtualJoystick& joy,
                        NavSession* nav,
                        double delta_deg,
                        double deg_per_cam_px) {
    const double fallback_dpp = joy.effective_deg_per_camera_px720(
        (nav != nullptr) ? nav->calibrated_deg_per_camera_px() : std::nullopt);
    const double dpp = std::clamp((std::abs(deg_per_cam_px) > 1e-6) ? deg_per_cam_px : fallback_dpp,
                                  0.08, 0.45);
    const double rem_deg = normalize_angle_deg(delta_deg);
    SegmentedYawConfig cfg{};
    cfg.max_seg_px = 180.0;
    cfg.min_rem_px = std::max(4.0, 4.0 / dpp);
    cfg.steps = 8;
    cfg.step_dt_s = 0.025;
    cfg.inter_seg_wait_s = 0.12;
    cfg.max_segments = 6;
    cfg.stop_on_drag_fail = false;
    (void)drag_yaw_degrees(
        joy,
        rem_deg,
        dpp,
        cfg,
        [&]() { return ctx.should_stop(); },
        [&](double s) { sleep_interruptible(ctx, s); },
        [&](double step_px, bool /*ok*/) {
            if (nav != nullptr && nav->active()) {
                (void)nav->record_yaw_delta(static_cast<float>(step_px * dpp));
            }
        });
}

const CoastalSegmenterAI* active_coastal_segmenter(const TaskContext& ctx) {
    // ModelRegistry 默认懒加载：必须走 resolve_coastal_segmenter 触发按需载入（内置单次失败记忆，无重复读盘）。
    return ctx.coastal_ai ? ctx.coastal_ai->resolve_coastal_segmenter(ctx.resolver) : nullptr;
}

const BeachSegmenterAI* active_beach_segmenter(const TaskContext& ctx) {
    return ctx.coastal_ai ? ctx.coastal_ai->resolve_beach_segmenter(ctx.resolver) : nullptr;
}

// 优先调用 segment_coastal_scene（接入 coastal_seg.onnx + 按需 beach_seg.onnx 协同，未就绪时平滑降级纯 C++ segment_open_ocean），
// 仅当 ocean_ratio >= 0.02 时合并连通近海冷白浪（并排除木码头掩膜）以防顶白浪空气墙。
struct SurfAwareOceanCheck {
    OceanSegmentResult raw;
    Image effective_mask;
    double raw_deep_ratio = 0.0;
    double effective_ratio = 0.0;
    double horizon_ratio = 0.0;
    double ahead_corridor_water = 0.0;
    double lower_ocean_ratio = 0.0;
    double tidal_ratio = 0.0;
    bool used_coastal_seg_onnx = false;
    bool used_beach_seg_onnx = false;
    bool on_tidal_flat = false;
    bool is_sky_only = false;
    bool is_snow_false_positive = false;

    ImageView mask_view() const noexcept {
        return effective_mask.empty() ? raw.mask_small.view() : effective_mask.view();
    }

    // 要求存在真实深海或连通翠绿赶海浅滩锚点，并拦截冬季蓝白雪地假海误判。
    bool arrived_at_coast() const noexcept {
        if (is_sky_only || is_snow_false_positive) return false;
        const bool deep_anchor =
            raw_deep_ratio >= 0.055 || (raw_deep_ratio >= 0.020 && effective_ratio >= 0.16);
        const bool tidal_anchor =
            (on_tidal_flat && (effective_ratio >= 0.08 || tidal_ratio >= 0.12)) ||
            (tidal_ratio >= 0.20 && (lower_ocean_ratio >= 0.03 || effective_ratio >= 0.10));
        return (deep_anchor || tidal_anchor) &&
               (effective_ratio >= kCoastArrivedOceanRatio ||
                ahead_corridor_water >= kAheadCorridorWaterStopThresh ||
                tidal_ratio >= 0.18);
    }
};

// 实测冬季蓝夜/黎明内陆雪地会触发 coastal_seg 假海（snow=0.55..0.77, teal=0.006..0.015），
// 而真雪崖海岸与东岸真海均含显著青绿水色（teal=0.29..0.39），晴天合成海 snow=0。
bool detect_winter_snow_false_ocean(const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || frame_bgr.width() < 16 || frame_bgr.height() < 16) {
        return false;
    }
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    const int y0 = h / 10;
    const int y1 = (h * 9) / 10;
    const int step = std::max(2, std::min(w, h) / 90);
    int total = 0;
    int snow_px = 0;
    int white_px = 0;
    int teal_px = 0;
    const int ch = frame_bgr.channels();
    for (int y = y0; y < y1; y += step) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = 0; x < w; x += step) {
            const int b = row[x * ch + 0];
            const int g = row[x * ch + 1];
            const int r = row[x * ch + 2];
            const int mx = std::max({r, g, b});
            const int mn = std::min({r, g, b});
            const int d = mx - mn;
            double hue_deg = 0.0;
            if (d > 0) {
                if (mx == r) {
                    hue_deg = 60.0 * std::fmod((static_cast<double>(g - b) / d) + 6.0, 6.0);
                } else if (mx == g) {
                    hue_deg = 60.0 * ((static_cast<double>(b - r) / d) + 2.0);
                } else {
                    hue_deg = 60.0 * ((static_cast<double>(r - g) / d) + 4.0);
                }
            }
            const int sat = (mx > 0) ? (d * 255 / mx) : 0;
            const double h180 = hue_deg * 0.5;
            if (h180 >= 98.0 && h180 <= 124.0 && sat <= 150 && mx >= 195) {
                ++snow_px;
            }
            if (sat <= 45 && mx >= 195) {
                ++white_px;
            }
            if (h180 >= 70.0 && h180 <= 102.0 && sat >= 65) {
                ++teal_px;
            }
            ++total;
        }
    }
    if (total <= 0) return false;
    const double snow_ratio = static_cast<double>(snow_px) / static_cast<double>(total);
    const double white_ratio = static_cast<double>(white_px) / static_cast<double>(total);
    const double teal_ratio = static_cast<double>(teal_px) / static_cast<double>(total);
    // 兼顾蓝夜高饱和雪地与黎明低彩度白雪（实测 Run 16b 广场 snow=0.295, white=0.271, teal=0.036，
    // 而真雪海 teal=0.527、晴天真海 snow=0.000/teal=0.168）。
    return (snow_ratio >= 0.42 && teal_ratio < 0.06) ||
           ((snow_ratio >= 0.28 || white_ratio >= 0.28) && teal_ratio < 0.055);
}

double nearest_water_dist_tiles(const WeightedTraversableGrid& grid,
                                double px,
                                double py,
                                int max_radius = 12) {
    if (grid.empty()) return 0.0;
    const int cx = std::clamp(static_cast<int>(std::floor(px)), 0, grid.width() - 1);
    const int cy = std::clamp(static_cast<int>(std::floor(py)), 0, grid.height() - 1);
    double best_d2 = static_cast<double>(max_radius + 1) * static_cast<double>(max_radius + 1);
    const int y0 = std::max(0, cy - max_radius);
    const int y1 = std::min(grid.height() - 1, cy + max_radius);
    const int x0 = std::max(0, cx - max_radius);
    const int x1 = std::min(grid.width() - 1, cx + max_radius);
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const auto k = grid.cell_kind(x, y);
            if (k == GridCellKind::WaterDeep) {
                const double dx = (static_cast<double>(x) + 0.5) - px;
                const double dy = (static_cast<double>(y) + 0.5) - py;
                best_d2 = std::min(best_d2, dx * dx + dy * dy);
            }
        }
    }
    return std::sqrt(best_d2);
}

// 测量从 (px, py) 出发沿真实可通行地形（尊重高程差 <=1、障碍与会话封边）到海平面外海岸边的拓扑最短步行距离：
// 1) 当地图含高程数据时，仅承认 elev <= 1 的低地/沙滩外海邻接格，彻底杜绝站在 elev>=2 高崖隔沉水护城河远眺大海误判「距海 <=6.5 格」；
// 2) 当无高程数据时（合成平面单测），退化为严格可通行 8 邻域步行拓扑距离。
double nearest_outer_ocean_dist_tiles(const WeightedTraversableGrid& grid,
                                      const std::vector<std::uint8_t>& outer_mask,
                                      bool has_outer_ocean,
                                      double px,
                                      double py,
                                      int max_radius = 18) {
    if (grid.empty()) return 0.0;
    if (!has_outer_ocean || outer_mask.size() != static_cast<std::size_t>(grid.width() * grid.height())) {
        return nearest_water_dist_tiles(grid, px, py, max_radius);
    }
    const int w = grid.width();
    const int h = grid.height();
    const int cx0 = std::clamp(static_cast<int>(std::floor(px)), 0, w - 1);
    const int cy0 = std::clamp(static_cast<int>(std::floor(py)), 0, h - 1);
    const auto start_opt = grid.nearest_walkable_cell(cx0, cy0, 2);
    if (!start_opt.has_value()) {
        return static_cast<double>(max_radius + 1);
    }

    const int sx = start_opt->x;
    const int sy = start_opt->y;
    const int x0 = std::max(0, sx - max_radius);
    const int x1 = std::min(w - 1, sx + max_radius);
    const int y0 = std::max(0, sy - max_radius);
    const int y1 = std::min(h - 1, sy + max_radius);
    const int bw = x1 - x0 + 1;
    const int bh = y1 - y0 + 1;
    const double inf_d = static_cast<double>(max_radius + 1);
    std::vector<double> dist(static_cast<std::size_t>(bw * bh), inf_d);

    auto lidx = [&](int gx, int gy) noexcept -> std::size_t {
        return static_cast<std::size_t>((gy - y0) * bw + (gx - x0));
    };
    const bool check_elev = grid.has_elevation();
    auto touches_outer_sea = [&](int gx, int gy) noexcept -> bool {
        if (check_elev && grid.elevation_at(gx, gy) > 1u) return false;
        for (int d = 0; d < 4; ++d) {
            const int nx = gx + kDx4[d];
            const int ny = gy + kDy4[d];
            if (!grid.in_bounds(nx, ny)) continue;
            if (outer_mask[static_cast<std::size_t>(ny * w + nx)] != 0u) return true;
        }
        return false;
    };

    struct BfsNode {
        double d = 0.0;
        int x = 0;
        int y = 0;
        bool operator>(const BfsNode& rhs) const noexcept { return d > rhs.d; }
    };
    std::priority_queue<BfsNode, std::vector<BfsNode>, std::greater<BfsNode>> pq;
    const double init_off = std::hypot(static_cast<double>(sx) + 0.5 - px,
                                       static_cast<double>(sy) + 0.5 - py);
    dist[lidx(sx, sy)] = init_off;
    pq.push({init_off, sx, sy});

    constexpr int kDx8Local[8] = {1, -1, 0, 0, 1, 1, -1, -1};
    constexpr int kDy8Local[8] = {0, 0, 1, -1, 1, -1, 1, -1};
    double best_coast = inf_d;
    while (!pq.empty()) {
        const BfsNode cur = pq.top();
        pq.pop();
        if (cur.d >= best_coast - 1e-6 || cur.d > static_cast<double>(max_radius)) continue;
        if (cur.d > dist[lidx(cur.x, cur.y)] + 1e-6) continue;
        if (touches_outer_sea(cur.x, cur.y)) {
            best_coast = std::min(best_coast, cur.d + 1.0);
            continue;
        }
        for (int d = 0; d < 8; ++d) {
            const int nx = cur.x + kDx8Local[d];
            const int ny = cur.y + kDy8Local[d];
            if (nx < x0 || nx > x1 || ny < y0 || ny > y1) continue;
            if (!std::isfinite(grid.edge_cost(cur.x, cur.y, nx, ny))) continue;
            const double step_len = (d < 4) ? 1.0 : 1.41421356237;
            const double nd = cur.d + step_len;
            if (nd > static_cast<double>(max_radius)) continue;
            const std::size_t ni = lidx(nx, ny);
            if (nd + 1e-6 < dist[ni]) {
                dist[ni] = nd;
                pq.push({nd, nx, ny});
            }
        }
    }
    return best_coast;
}

SurfAwareOceanCheck evaluate_ocean_with_surf(const ImageView& frame_bgr,
                                             const CoastalSegmenterAI* seg_ai = nullptr,
                                             const CoordMapper* mapper = nullptr,
                                             const TaskContext* beach_ctx = nullptr) {
    SurfAwareOceanCheck out{};
    // 复用单帧降采样缓存，使同帧 coastal_seg 与按需 beach_seg 共享缩放输入。
    perception::FramePerception nav_fp;
    std::optional<perception::onnx::ScopedFramePerception> nav_fp_scope;
    if (!frame_bgr.empty() && !perception::onnx::ScopedFramePerception::matches_frame(frame_bgr)) {
        nav_fp.reset_for_frame(frame_bgr, 0u);
        nav_fp_scope.emplace(nav_fp, /*detach_on_exit=*/true);
    }
    CoastalSceneSegment scene =
        segment_coastal_scene(frame_bgr, seg_ai, mapper, /*allow_onnx=*/true, /*beach_seg=*/nullptr, false);
    if (beach_ctx != nullptr && scene.used_coastal_seg_onnx &&
        needs_beach_seg_synergy(frame_bgr, scene, /*force_beach_seg=*/false)) {
        if (const BeachSegmenterAI* beach_ai = active_beach_segmenter(*beach_ctx); beach_ai != nullptr) {
            apply_beach_seg_synergy_if_needed(frame_bgr, scene, beach_ai, mapper, false);
        }
    }
    out.used_coastal_seg_onnx = scene.used_coastal_seg_onnx;
    out.used_beach_seg_onnx = scene.used_beach_seg_onnx;
    out.raw = scene.ocean;
    out.raw_deep_ratio = scene.raw_deep_ocean_ratio;
    out.tidal_ratio = scene.tidal_ratio;
    out.on_tidal_flat = scene.on_tidal_flat;
    out.effective_ratio = out.raw.ocean_ratio;
    if (out.raw.ocean_ratio >= kSurfExtendMinOceanRatio && !out.raw.mask_small.empty()) {
        out.effective_mask = extend_ocean_with_surf(
            frame_bgr, out.raw.mask_small.view(), scene.pier_mask_small.view());
        if (!out.effective_mask.empty()) {
            const int total = out.effective_mask.width() * out.effective_mask.height();
            if (total > 0) {
                out.effective_ratio = std::max(
                    out.raw.ocean_ratio,
                    static_cast<double>(count_nonzero(out.effective_mask.view())) /
                        static_cast<double>(total));
            }
        }
    }
    const ImageView mv = out.mask_view();
    out.horizon_ratio = ahead_horizon_ocean_ratio(mv);
    if (!mv.empty()) {
        const int w = mv.width();
        const int h = mv.height();
        const Rect ahead_r{w * 540 / 1280, h * 230 / 720,
                           std::max(1, w * 200 / 1280), std::max(1, h * 180 / 720)};
        out.ahead_corridor_water = static_cast<double>(count_nonzero(mv, ahead_r)) /
                                   static_cast<double>(std::max(1, ahead_r.area()));
        // 防仰角/对话夜空误判海面：若掩膜仅悬在顶部 35% 天空带且中下部（y >= 35%）海洋占比 < 1.5%、
        // 正前方走廊 < 2%，判定为纯天空误分割，绝不触发到位。
        const int split_y = std::clamp(static_cast<int>(std::lround(h * 0.35)), 1, std::max(1, h - 1));
        const Rect lower_r{0, split_y, w, std::max(1, h - split_y)};
        out.lower_ocean_ratio = static_cast<double>(count_nonzero(mv, lower_r)) /
                                static_cast<double>(std::max(1, lower_r.area()));
        out.is_sky_only = (out.effective_ratio > 0.0) &&
                          (out.lower_ocean_ratio < 0.015) &&
                          (out.ahead_corridor_water < 0.02);
    }
    if (out.effective_ratio > 0.0 && detect_winter_snow_false_ocean(frame_bgr)) {
        out.is_snow_false_positive = true;
        out.horizon_ratio = 0.0;
    }
    return out;
}

// 朝当前镜头正前方守卫直走最多 max_s 秒，实时检测见海早停（含白浪扩展防空气墙）与卡墙。
bool guarded_walk_to_ocean(TaskContext& ctx,
                           VirtualJoystick& joy,
                           NavSession* nav,
                           double max_s,
                           bool& out_stalled,
                           Image& io_last_frame) {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "walk_to_ocean");
    out_stalled = false;
    auto move_guard = ::petit::common::make_scope_guard([&joy]() { joy.release_move(); });

    if (ctx.should_stop()) {
        return false;
    }
    VisualOdometry2D local_vo;
    StallDetector local_stall(4, 1.2, 0.15);
    services::ServiceContext dlg_sctx = petit::detail::make_service_context(ctx);
    dlg_sctx.is_idle_hud = [&ctx](const ImageView& f, const CoordMapper& m) {
        return (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(f, m)) ||
               petit::detail::is_main_world_hud(ctx, f);
    };
    services::DialogueService dlg_svc{};
    services::GuardPolicy dlg_policy = services::GuardPolicy::standard();
    dlg_policy.exclude_beach_cream = true;
    std::uint64_t dlg_frame_seq = 0;
    double walked = 0.0;
    double last_jump_s = -1e9;
    while (walked < max_s && !ctx.should_stop()) {
        const double seg = std::min(0.25, max_s - walked);
        const bool release_now = (walked + seg + 1e-4 >= max_s);
        (void)joy.step_move(-VirtualJoystick::kPi * 0.5, 1.0, seg, release_now);
        walked += seg;
        if (ctx.should_stop()) break;

        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) continue;

        // 直行途中遇到 1 层台子/小溪亮出黄色跳跃圆钮：仅在开启自动跳跃时保持前推并发按跳翻越。
        bool auto_jumped = false;
        if (nav != nullptr && nav->auto_jump_on_prompt() &&
            ctx.mapper != nullptr && ctx.clock != nullptr && (ctx.clock->now_s() - last_jump_s) >= 0.55 &&
            ::petit::JumpPromptDetector::is_visible(cap.value.view(), *ctx.mapper)) {
            (void)joy.tap_slot("jump_button", 0.05, !release_now);
            last_jump_s = ctx.clock->now_s();
            auto_jumped = true;
        }

        if (nav != nullptr && nav->active()) {
            MotionCommand cmd{seg, true, false, 0.0, 1.0, 0.0};
            (void)nav->record_motion(io_last_frame, cap.value, cmd);
            if (!auto_jumped && nav->is_stalled()) {
                out_stalled = true;
                io_last_frame = std::move(cap.value);
                return false;
            }
        } else if (!io_last_frame.empty()) {
            const auto obs = local_vo.estimate(io_last_frame.view(), cap.value.view());
            if (!auto_jumped && local_stall.update(true, obs)) {
                out_stalled = true;
                io_last_frame = std::move(cap.value);
                return false;
            }
        }

        // 对话弹窗/奶油气泡在场时镜头会被抬起露夜空，严禁误判到位，经会话级 DialogueService::evaluate 统一判定并交外层自愈。
        if (ctx.mapper != nullptr) {
            perception::FramePerception dlg_fp;
            if (++dlg_frame_seq == 0u) dlg_frame_seq = 1u;
            dlg_fp.reset_for_frame(cap.value.view(), dlg_frame_seq);
            const double now_s = ctx.clock != nullptr ? ctx.clock->now_s() : 0.0;
            const auto dlg_v = dlg_svc.evaluate(dlg_fp, dlg_sctx, dlg_policy, now_s);
            if (dlg_v.bubble_active) {
                out_stalled = true;
                io_last_frame = std::move(cap.value);
                return false;
            }
        }

        const auto ocheck = evaluate_ocean_with_surf(
            cap.value.view(), active_coastal_segmenter(ctx), ctx.mapper, &ctx);
        io_last_frame = std::move(cap.value);
        if (ocheck.arrived_at_coast()) {
            return true;
        }
    }
    return false;
}

} // namespace

NavTaskProfile nav_profile_from_tag(std::string_view task_tag) noexcept {
    if (common::ieq_ascii(task_tag, "woodcutting") || common::ieq_ascii(task_tag, "auto_woodcutting")) {
        return NavTaskProfile::Woodcutting;
    }
    if (common::ieq_ascii(task_tag, "coastal_fishing")) return NavTaskProfile::CoastalFishing;
    if (common::ieq_ascii(task_tag, "river_fishing")) return NavTaskProfile::RiverFishing;
    if (common::ieq_ascii(task_tag, "bazaar_fishing") || common::ieq_ascii(task_tag, "bazaar_bridge_fishing")) {
        return NavTaskProfile::BazaarFishing;
    }
    if (common::ieq_ascii(task_tag, "coastal_pickup")) return NavTaskProfile::CoastalPickup;
    if (common::ieq_ascii(task_tag, "bug_catch") || common::ieq_ascii(task_tag, "auto_bug_catch")) {
        return NavTaskProfile::BugCatch;
    }
    if (common::ieq_ascii(task_tag, "tongs") || common::ieq_ascii(task_tag, "tongs_catch") ||
        common::ieq_ascii(task_tag, "auto_tongs")) {
        return NavTaskProfile::TongsCatch;
    }
    if (common::ieq_ascii(task_tag, "npc_chat")) return NavTaskProfile::NpcChat;
    if (common::ieq_ascii(task_tag, "navigate_to_coast") || common::ieq_ascii(task_tag, "coast")) {
        return NavTaskProfile::NavigateToCoast;
    }
    return NavTaskProfile::AutoNavigate;
}

std::optional<TileCoord> NavSession::find_nearest_shore_tile_filtered(
    float tx,
    float ty,
    std::string_view task_tag,
    const std::set<std::pair<int, int>>* excluded_shores) const {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "find_shore_tile");
    if (!active_ || grid_.empty() || !std::isfinite(tx) || !std::isfinite(ty)) return std::nullopt;
    const int w = grid_.width();
    const int h = grid_.height();
    bool has_outer = false;
    const std::vector<std::uint8_t> outer = compute_outer_ocean_mask(grid_, &has_outer);
    const DockDepartureResult dock_dep = plan_dock_departure(Point{
        std::clamp(static_cast<int>(std::floor(tx)), 0, w - 1),
        std::clamp(static_cast<int>(std::floor(ty)), 0, h - 1),
    });

    auto is_excluded = [&](int gx, int gy) noexcept {
        return excluded_shores != nullptr && excluded_shores->count({gx, gy}) > 0;
    };
    auto in_dock_or_apron = [&](int gx, int gy) noexcept {
        return dock_dep.is_dock_cell(gx, gy) || dock_dep.is_in_safety_apron(gx, gy);
    };

    auto check_shore_adj = [&](int gx, int gy, bool require_outer) -> std::pair<bool, bool> {
        if (require_outer) {
            return check_adj_outer_ocean(grid_, outer, gx, gy);
        }
        return grid_detail::check_grid_adj_kind(grid_, gx, gy, GridCellKind::WaterDeep);
    };

    // 1. 单源 Dijkstra 计算真实绕河/绕建筑步行代价（严格复用 grid_.edge_cost 与区域权限），
    //    彻底替代纯直线欧氏距离选岸，防止执着冲击被宽河隔断的假近岸！
    const int sx0 = std::clamp(static_cast<int>(std::floor(tx)), 0, w - 1);
    const int sy0 = std::clamp(static_cast<int>(std::floor(ty)), 0, h - 1);
    if (const auto start_opt = grid_.nearest_walkable_cell(sx0, sy0, 8); start_opt.has_value()) {
        const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
        std::vector<double> dist(n, kInfCost);
        auto idx_of = [w](int gx, int gy) noexcept {
            return static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) + static_cast<std::size_t>(gx);
        };
        struct Node {
            double cost = 0.0;
            int idx = 0;
            bool operator>(const Node& rhs) const noexcept { return cost > rhs.cost; }
        };
        std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
        const std::size_t sidx = idx_of(start_opt->x, start_opt->y);
        dist[sidx] = 0.0;
        pq.push({0.0, static_cast<int>(sidx)});

        while (!pq.empty()) {
            const Node cur = pq.top();
            pq.pop();
            const auto cidx = static_cast<std::size_t>(cur.idx);
            if (cur.cost > dist[cidx] + 1e-9) continue;
            const int cx = cur.idx % w;
            const int cy = cur.idx / w;
            for (int d = 0; d < 8; ++d) {
                const int nx = cx + kDx8[d];
                const int ny = cy + kDy8[d];
                if (!grid_.in_bounds(nx, ny)) continue;
                const double ec = grid_.edge_cost(cx, cy, nx, ny);
                if (!std::isfinite(ec)) continue;
                const double nc = cur.cost + ec;
                const std::size_t nidx = idx_of(nx, ny);
                if (nc + 1e-9 < dist[nidx]) {
                    dist[nidx] = nc;
                    pq.push({nc, static_cast<int>(nidx)});
                }
            }
        }

        auto pick_dijkstra = [&](bool require_outer, bool avoid_cliff, bool prefer_open_beach,
                                 int max_elev, bool avoid_dock_apron) -> std::optional<TileCoord> {
            std::optional<TileCoord> best;
            double best_cost = std::numeric_limits<double>::infinity();
            double best_d2 = std::numeric_limits<double>::infinity();
            bool best_pref = false;
            const bool filter_elev = (max_elev >= 0) && grid_.has_elevation();
            for (int gy = 0; gy < h; ++gy) {
                for (int gx = 0; gx < w; ++gx) {
                    const double c = dist[idx_of(gx, gy)];
                    if (!std::isfinite(c)) continue;
                    if (grid_.cell_kind(gx, gy) != GridCellKind::Walkable) continue;
                    if (filter_elev && static_cast<int>(grid_.elevation_at(gx, gy)) > max_elev) continue;
                    if (is_excluded(gx, gy)) continue;
                    if (dock_dep.is_dock_cell(gx, gy)) continue;
                    if (avoid_dock_apron && in_dock_or_apron(gx, gy)) continue;
                    if (!is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, task_tag)) {
                        continue;
                    }
                    if (avoid_cliff && grid_detail::has_grid_neighbor_kind8(grid_, gx, gy, GridCellKind::CliffHigh)) continue;
                    if (prefer_open_beach && count_unwalkable_neighbors8(grid_, gx, gy) > 4) continue;
                    const auto [adj8, adj4] = check_shore_adj(gx, gy, require_outer);
                    if (!adj8) continue;

                    const double dx = static_cast<double>(gx) + 0.5 - static_cast<double>(tx);
                    const double dy = static_cast<double>(gy) + 0.5 - static_cast<double>(ty);
                    const double d2 = dx * dx + dy * dy;
                    const bool better =
                        (c + 1e-6 < best_cost) ||
                        (std::abs(c - best_cost) <= 1e-6 &&
                         ((adj4 && !best_pref) || (adj4 == best_pref && d2 + 1e-9 < best_d2)));
                    if (better) {
                        best_cost = c;
                        best_d2 = d2;
                        best_pref = adj4;
                        best = TileCoord{gx, gy};
                    }
                }
            }
            return best;
        };

        // 严格优先选择海平面真沙滩 (elev==0) -> 低地岸边 (elev<=1)，并优先避开大码头 4 格安全围裙，
        // 杜绝把紧贴沉水护城河的 elev>=2 雪崖边或码头围裙当成海滩目标！
        if (has_outer) {
            for (bool avoid_apron : {true, false}) {
                if (!avoid_apron && dock_dep.safety_apron.empty()) continue;
                for (int me : {0, 1, -1}) {
                    if (me >= 0 && !grid_.has_elevation()) continue;
                    if (auto open_safe = pick_dijkstra(true, true, true, me, avoid_apron); open_safe.has_value()) {
                        return open_safe;
                    }
                    if (auto safe = pick_dijkstra(true, true, false, me, avoid_apron); safe.has_value()) {
                        return safe;
                    }
                }
                if (auto any_outer = pick_dijkstra(true, false, false, -1, avoid_apron); any_outer.has_value()) {
                    return any_outer;
                }
            }
            // 全图存在真实外海（has_outer==true）而当前起点在局部孤立微岛无法 Dijkstra 直连外海时，
            // 严禁降级去选内陆圆池塘/窄河（require_outer=false），交由下方 search_euclid(require_outer=true) 指向真外海脱困！
        } else {
            if (auto safe_any = pick_dijkstra(false, true, false, grid_.has_elevation() ? 1 : -1, true);
                safe_any.has_value()) {
                return safe_any;
            }
            if (auto any_w = pick_dijkstra(false, false, false, -1, false); any_w.has_value()) return any_w;
        }
    }

    // 2. 兜底回退（兼容隔离合成图单测）：当 Dijkstra 无可达岸格时，按欧氏距离选最近未排除岸格。
    auto search_euclid = [&](bool require_outer, bool avoid_cliff, bool honor_excl,
                             bool avoid_dock_apron) -> std::optional<TileCoord> {
        std::optional<TileCoord> best;
        double best_d2 = std::numeric_limits<double>::infinity();
        bool best_pref = false;
        for (int gy = 0; gy < h; ++gy) {
            for (int gx = 0; gx < w; ++gx) {
                if (grid_.cell_kind(gx, gy) != GridCellKind::Walkable) continue;
                if (honor_excl && is_excluded(gx, gy)) continue;
                if (dock_dep.is_dock_cell(gx, gy)) continue;
                if (avoid_dock_apron && in_dock_or_apron(gx, gy)) continue;
                if (!is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, task_tag)) {
                    continue;
                }
                if (avoid_cliff && grid_detail::has_grid_neighbor_kind8(grid_, gx, gy, GridCellKind::CliffHigh)) continue;
                const auto [adj8, adj4] = check_shore_adj(gx, gy, require_outer);
                if (!adj8) continue;

                const double dx = static_cast<double>(gx) + 0.5 - static_cast<double>(tx);
                const double dy = static_cast<double>(gy) + 0.5 - static_cast<double>(ty);
                const double d2 = dx * dx + dy * dy;
                if (d2 + 1e-9 < best_d2 || (std::abs(d2 - best_d2) <= 1e-9 && adj4 && !best_pref)) {
                    best_d2 = d2;
                    best_pref = adj4;
                    best = TileCoord{gx, gy};
                }
            }
        }
        return best;
    };

    for (bool avoid_apron : {true, false}) {
        if (!avoid_apron && dock_dep.safety_apron.empty()) continue;
        for (bool honor_excl : {true, false}) {
            if (!honor_excl && excluded_shores == nullptr) break;
            if (has_outer) {
                if (auto safe = search_euclid(true, true, honor_excl, avoid_apron); safe.has_value()) return safe;
                if (auto any_outer = search_euclid(true, false, honor_excl, avoid_apron); any_outer.has_value()) {
                    return any_outer;
                }
            }
            if (auto safe_any = search_euclid(false, true, honor_excl, avoid_apron); safe_any.has_value()) {
                return safe_any;
            }
            if (auto any_w = search_euclid(false, false, honor_excl, avoid_apron); any_w.has_value()) return any_w;
        }
    }
    return std::nullopt;
}

std::optional<TileCoord> NavSession::find_nearest_shore_tile(float tx,
                                                             float ty,
                                                             std::string_view task_tag) const {
    return find_nearest_shore_tile_filtered(tx, ty, task_tag, nullptr);
}

std::vector<TileCoord> NavSession::build_patrol_waypoints(std::string_view task_tag,
                                                          int stride_tiles,
                                                          int max_points) const {
    if (!active_ || grid_.empty() || max_points <= 0) return {};
    const int stride = std::max(1, stride_tiles);
    const std::string_view tag = effective_task_tag(task_tag);
    const NavTaskProfile prof = nav_profile_from_tag(tag);

    auto is_safe_flat = [&](int gx, int gy) {
        return grid_.cell_kind(gx, gy) == GridCellKind::Walkable &&
               is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, tag);
    };

    // 1. 海岸画像（海钓 / 赶海 / 赶海钳 / 返海）：优先沿与外海连通的平地海岸环带布点，
    //    避开内陆塘、陡崖及大码头本体与外围 4 格安全围裙（防巡海重新游回码头）。
    if (prof == NavTaskProfile::CoastalFishing || prof == NavTaskProfile::CoastalPickup ||
        prof == NavTaskProfile::TongsCatch || prof == NavTaskProfile::NavigateToCoast) {
        bool has_outer = false;
        const std::vector<std::uint8_t> outer = compute_outer_ocean_mask(grid_, &has_outer);
        if (has_outer) {
            const DockDepartureResult dock_dep = plan_dock_departure();
            std::vector<TileCoord> shore_tiles;
            std::vector<TileCoord> shore_with_cliff;
            std::vector<TileCoord> shore_apron_fallback;
            for (int gy = 0; gy < grid_.height(); ++gy) {
                for (int gx = 0; gx < grid_.width(); ++gx) {
                    if (!is_safe_flat(gx, gy)) continue;
                    if (dock_dep.is_dock_cell(gx, gy)) continue;
                    const auto [adj8, adj4] = check_adj_outer_ocean(grid_, outer, gx, gy);
                    (void)adj4;
                    if (!adj8) continue;
                    if (dock_dep.is_in_safety_apron(gx, gy)) {
                        shore_apron_fallback.push_back({gx, gy});
                        continue;
                    }
                    if (grid_detail::has_grid_neighbor_kind8(grid_, gx, gy, GridCellKind::CliffHigh)) {
                        shore_with_cliff.push_back({gx, gy});
                    } else {
                        shore_tiles.push_back({gx, gy});
                    }
                }
            }
            auto& ring = !shore_tiles.empty()
                             ? shore_tiles
                             : (!shore_with_cliff.empty() ? shore_with_cliff : shore_apron_fallback);
            if (!ring.empty()) {
                double cx = 0.0, cy = 0.0;
                for (const auto& t : ring) {
                    cx += t.center_x();
                    cy += t.center_y();
                }
                cx /= static_cast<double>(ring.size());
                cy /= static_cast<double>(ring.size());
                std::sort(ring.begin(), ring.end(), [&](const TileCoord& a, const TileCoord& b) {
                    const double aa = std::atan2(a.center_y() - cy, a.center_x() - cx);
                    const double ab = std::atan2(b.center_y() - cy, b.center_x() - cx);
                    return (std::abs(aa - ab) > 1e-6) ? (aa < ab)
                                                      : (std::hypot(a.center_x() - cx, a.center_y() - cy) <
                                                         std::hypot(b.center_x() - cx, b.center_y() - cy));
                });
                return subsample_chain_with_stride(ring, stride, max_points);
            }
        }
    }

    // 2. 河流画像（河钓）：沿 NarrowRiver 或内陆非外海 WaterDeep 河岸平地布点，优先木桥落点。
    if (prof == NavTaskProfile::RiverFishing) {
        const std::vector<std::uint8_t> outer = compute_outer_ocean_mask(grid_);
        const int w = grid_.width();
        std::vector<std::pair<TileCoord, bool>> river_banks;
        for (int gy = 0; gy < grid_.height(); ++gy) {
            for (int gx = 0; gx < grid_.width(); ++gx) {
                const GridCellKind k = grid_.cell_kind(gx, gy);
                if (k != GridCellKind::Walkable && k != GridCellKind::Bridge) continue;
                if (!is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, tag)) continue;
                if (grid_detail::has_grid_neighbor_kind8(grid_, gx, gy, GridCellKind::CliffHigh)) continue;

                bool adj_river = false;
                bool near_bridge = (k == GridCellKind::Bridge);
                for (int d = 0; d < 8; ++d) {
                    const int nx = gx + kDx8[d];
                    const int ny = gy + kDy8[d];
                    if (!grid_.in_bounds(nx, ny)) continue;
                    const GridCellKind nk = grid_.cell_kind(nx, ny);
                    if (nk == GridCellKind::NarrowRiver ||
                        (nk == GridCellKind::WaterDeep && outer[static_cast<std::size_t>(ny * w + nx)] == 0)) {
                        adj_river = true;
                    }
                    if (nk == GridCellKind::Bridge) near_bridge = true;
                }
                if (adj_river) river_banks.push_back({{gx, gy}, near_bridge});
            }
        }
        if (!river_banks.empty()) {
            // 优先从木桥落点起链，贪心最近邻串起河岸环线。
            std::vector<std::uint8_t> used(river_banks.size(), 0);
            std::size_t start_i = 0;
            for (std::size_t i = 0; i < river_banks.size(); ++i) {
                if (river_banks[i].second) {
                    start_i = i;
                    break;
                }
            }
            std::vector<TileCoord> ordered;
            ordered.reserve(river_banks.size());
            std::size_t cur = start_i;
            used[cur] = 1;
            ordered.push_back(river_banks[cur].first);
            for (std::size_t step = 1; step < river_banks.size(); ++step) {
                std::size_t best_j = cur;
                double best_score = std::numeric_limits<double>::infinity();
                for (std::size_t j = 0; j < river_banks.size(); ++j) {
                    if (used[j] != 0) continue;
                    const double d = std::hypot(river_banks[j].first.center_x() - ordered.back().center_x(),
                                                river_banks[j].first.center_y() - ordered.back().center_y());
                    const double score = d - (river_banks[j].second ? 1.0 : 0.0);
                    if (score < best_score) {
                        best_score = score;
                        best_j = j;
                    }
                }
                if (best_j == cur) break;
                used[best_j] = 1;
                ordered.push_back(river_banks[best_j].first);
                cur = best_j;
            }
            return subsample_chain_with_stride(ordered, stride, max_points);
        }
    }

    // 3. 通用安全平地蛇形巡逻网（捕虫 / 砍树 / 街市 / NPC / 默认兜底）。
    int min_x = grid_.width(), min_y = grid_.height(), max_x = -1, max_y = -1;
    for (int gy = 0; gy < grid_.height(); ++gy) {
        for (int gx = 0; gx < grid_.width(); ++gx) {
            if (!is_safe_flat(gx, gy)) continue;
            min_x = std::min(min_x, gx);
            min_y = std::min(min_y, gy);
            max_x = std::max(max_x, gx);
            max_y = std::max(max_y, gy);
        }
    }
    if (max_x < min_x || max_y < min_y) return {};

    const int rows = (max_y - min_y) / stride + 1;
    const int cols = (max_x - min_x) / stride + 1;
    std::vector<TileCoord> cands;
    cands.reserve(static_cast<std::size_t>(rows * cols));
    std::set<std::pair<int, int>> seen;
    for (int br = 0; br < rows; ++br) {
        const int y0 = min_y + br * stride;
        const int y1 = std::min(max_y, y0 + stride - 1);
        const bool rev = (br % 2) != 0;
        for (int ci = 0; ci < cols; ++ci) {
            const int x0 = min_x + (rev ? (cols - 1 - ci) : ci) * stride;
            const int x1 = std::min(max_x, x0 + stride - 1);
            const double tx = 0.5 * static_cast<double>(x0 + x1);
            const double ty = 0.5 * static_cast<double>(y0 + y1);
            std::optional<TileCoord> pick;
            double best_score = std::numeric_limits<double>::infinity();
            for (int gy = y0; gy <= y1; ++gy) {
                for (int gx = x0; gx <= x1; ++gx) {
                    if (!is_safe_flat(gx, gy)) continue;
                    const double score = count_unwalkable_neighbors8(grid_, gx, gy) * 1.5 + std::hypot(gx - tx, gy - ty);
                    if (score + 1e-9 < best_score) {
                        best_score = score;
                        pick = TileCoord{gx, gy};
                    }
                }
            }
            if (pick.has_value() && seen.insert({pick->gx, pick->gy}).second) cands.push_back(*pick);
        }
    }

    const auto limit = static_cast<std::size_t>(max_points);
    if (cands.size() <= limit) return cands;
    if (limit == 1u) return {cands.front()};
    std::vector<TileCoord> out;
    out.reserve(limit);
    const double step = static_cast<double>(cands.size() - 1u) / static_cast<double>(limit - 1u);
    for (std::size_t i = 0; i < limit; ++i) {
        out.push_back(cands[std::min(static_cast<std::size_t>(std::lround(step * static_cast<double>(i))),
                                     cands.size() - 1u)]);
    }
    return out;
}

std::vector<TileCoord> NavSession::build_optimized_patrol_tour(std::string_view task_tag,
                                                               int stride_tiles,
                                                               int max_points,
                                                               bool closed_cycle) const {
    auto raw_wps = build_patrol_waypoints(task_tag, stride_tiles, max_points);
    if (raw_wps.size() < 2u || !active_ || grid_.empty()) {
        return raw_wps;
    }

    const std::string_view tag = effective_task_tag(task_tag);
    const NavTaskProfile prof = nav_profile_from_tag(tag);
    const bool coastal_profile =
        (prof == NavTaskProfile::CoastalFishing || prof == NavTaskProfile::CoastalPickup ||
         prof == NavTaskProfile::TongsCatch || prof == NavTaskProfile::NavigateToCoast);

    std::vector<FishingSpotCandidate> cands;
    cands.reserve(raw_wps.size());
    for (std::size_t i = 0; i < raw_wps.size(); ++i) {
        const auto& cur = raw_wps[i];
        const auto& nxt = raw_wps[(i + 1u) % raw_wps.size()];
        FishingSpotCandidate sp{};
        sp.id = "wp_" + std::to_string(cur.gx) + "_" + std::to_string(cur.gy);
        sp.kind = FishingSpotKind::Point;
        sp.stand = cur.to_point();
        sp.layer = grid_.has_elevation() ? static_cast<int>(grid_.elevation_at(cur.gx, cur.gy)) : 0;
        // 移动端虚拟摇杆采用连续切向角，绝不强绑 PC 8 向键盘转向。
        const double dx = nxt.center_x() - cur.center_x();
        const double dy = nxt.center_y() - cur.center_y();
        if (std::hypot(dx, dy) > 1e-6) {
            sp.body_yaw_deg = normalize_angle_deg(std::atan2(dx, -dy) * kRadToDeg);
            sp.view_yaw_deg = sp.body_yaw_deg;
        }
        cands.push_back(std::move(sp));
    }

    SpotTourPlanConfig plan_cfg{};
    plan_cfg.closed_cycle = closed_cycle;
    plan_cfg.selector.meters_per_cell = 0.6;
    plan_cfg.selector.walk_mps =
        (std::isfinite(calib_.v_walk) && calib_.v_walk > 0.2) ? (calib_.v_walk * 0.6) : 2.895;

    DockDepartureResult dock_dep{};
    const DockDepartureResult* dep_ptr = nullptr;
    if (coastal_profile) {
        dock_dep = plan_dock_departure();
        if (!dock_dep.forbidden_dock.empty()) {
            dep_ptr = &dock_dep;
        }
    }

    const Pose2D p = pose_.pose();
    const auto plan = plan_spot_tour(grid_, Vec2d{p.x, p.y}, cands, /*bodies=*/{}, plan_cfg, dep_ptr);
    if (plan.ordered_spots.empty()) {
        return raw_wps;
    }
    std::vector<TileCoord> out;
    out.reserve(plan.ordered_spots.size());
    for (const auto& sp : plan.ordered_spots) {
        out.push_back(TileCoord{sp.stand.x, sp.stand.y});
    }
    return out;
}

CoastNavResult NavSession::navigate_to_coast(TaskContext& ctx,
                                             VirtualJoystick& joy,
                                             double timeout_s,
                                             bool allow_uncached_map_fallback) {
    PETIT_OP_SPAN(common::OpCategory::Navigation, "navigate_to_coast");
    CoastNavResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "navigate_to_coast 缺少核心上下文";
        return res;
    }

    const double t0 = ctx.clock->now_s();
    const double deadline = t0 + std::clamp(timeout_s, 3.0, 300.0);
    Image last_frame;

    auto joy_release_guard = ::petit::common::make_scope_guard([&joy]() { joy.release_all(); });

    auto finish = [&](bool ok, bool arrived, std::string msg) -> CoastNavResult {
        joy.release_all();
        if (ctx.should_stop()) {
            res.ok = false;
            res.arrived = false;
            res.elapsed_s = std::max(0.0, ctx.clock->now_s() - t0);
            res.message = "任务已停止";
            return res;
        }
        res.ok = ok;
        res.arrived = arrived;
        res.elapsed_s = std::max(0.0, ctx.clock->now_s() - t0);
        res.message = std::move(msg);
        return res;
    };

    if (ctx.should_stop()) {
        return finish(false, false, "任务已停止");
    }

    bool pitch_locked = false;
    auto ensure_pitch_locked = [&]() {
        if (!pitch_locked && !ctx.should_stop()) {
            pitch_locked = ::petit::lock_top_down_pitch(ctx, joy, 3);
        }
    };

    // Tier 1：实拍帧直判（先极速排查误触对话/来电/播报；已见大片开阔海或近海白浪走廊零触控直接到位；
    // 远海地平线 >= 0.08 锁俯视后守卫直走 <= 2.2s）。
    if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
        last_frame = std::move(cap.value);
        {
            const ImageView lv = last_frame.view();
            const auto rec = ::petit::recover_from_accidental_dialogue(
                ctx, &joy, 12.0, /*relock_pitch_after=*/true, &lv);
            if (rec.was_blocked) {
                if (!rec.recovered || ctx.should_stop()) {
                    return finish(false, false, "误触发对话自愈失败或已停止");
                }
                pitch_locked = rec.relocked_pitch;
                if (auto fresh = ctx.frames->capture(); fresh.ok() && !fresh.value.empty()) {
                    last_frame = std::move(fresh.value);
                }
            }
        }
        bool has_outer_ocean = false;
        const std::vector<std::uint8_t> outer_ocean_mask =
            (active_ && !grid_.empty()) ? compute_outer_ocean_mask(grid_, &has_outer_ocean)
                                        : std::vector<std::uint8_t>{};
        // 纯缓存地图物理不变量：处于高程 >=2 的中高台地/山顶（>=0.61m）绝非海平面沙滩，全季节全昼夜通用。
        auto is_elevated_non_coast = [&](double px, double py) -> bool {
            if (!active_ || grid_.empty() || !grid_.has_elevation()) return false;
            const int gx = std::clamp(static_cast<int>(std::floor(px)), 0, std::max(0, grid_.width() - 1));
            const int gy = std::clamp(static_cast<int>(std::floor(py)), 0, std::max(0, grid_.height() - 1));
            return grid_.elevation_at(gx, gy) >= 2u;
        };
        const auto ocheck = evaluate_ocean_with_surf(
            last_frame.view(), active_coastal_segmenter(ctx), ctx.mapper, &ctx);
        bool inland_locked_by_map =
            active_ && has_map_anchor() && !grid_.empty() && pose_.pose().sigma_xy <= 2.5 &&
            (is_elevated_non_coast(pose_.pose().x, pose_.pose().y) ||
             nearest_outer_ocean_dist_tiles(grid_, outer_ocean_mask, has_outer_ocean,
                                            pose_.pose().x, pose_.pose().y, 12) > 8.0);
        PETIT_DBG_LOG(ctx, "[NAV_COAST_SEG] stage=tier1 coastal=" +
                               std::string(ocheck.used_coastal_seg_onnx ? "onnx" : "hsv") +
                               " beach=" + (ocheck.used_beach_seg_onnx ? "1" : "0") +
                               " ocean=" + std::to_string(ocheck.effective_ratio) +
                               " deep=" + std::to_string(ocheck.raw_deep_ratio) +
                               " tidal=" + std::to_string(ocheck.tidal_ratio) +
                               " horizon=" + std::to_string(ocheck.horizon_ratio));
        if (!inland_locked_by_map && ocheck.arrived_at_coast()) {
            // 有缓存岛图且尚未 M 图锚定时，先锚定校验外海距离与高程（仅 3~6s 且直接复用入 Tier 2），
            // 严禁站在内陆高台远眺海面误报“当前画面已在海边”。
            bool tier1_confirmed = true;
            if (active_ && !grid_.empty() && options_.allow_initial_map_open && !has_map_anchor()) {
                if (ctx.clock->now_s() + 4.5 >= deadline) {
                    tier1_confirmed = false;
                    inland_locked_by_map = true;
                } else {
                    const bool ok_rp = maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true);
                    if (!ok_rp) {
                        tier1_confirmed = false;
                        inland_locked_by_map = true;
                    } else {
                        const double real_dist = nearest_outer_ocean_dist_tiles(
                            grid_, outer_ocean_mask, has_outer_ocean, pose_.pose().x, pose_.pose().y, 18);
                        if (is_elevated_non_coast(pose_.pose().x, pose_.pose().y) || real_dist > 6.5) {
                            tier1_confirmed = false;
                            inland_locked_by_map = true;
                            detail::emit_warn(ctx, "开局远眺疑似见海，但缓存地图显示仍在高台或距外海偏远（dist=" +
                                                       std::to_string(real_dist) +
                                                       " 格），交由缓存 A* 寻路下山到海滩");
                        }
                    }
                }
            }
            if (tier1_confirmed) {
                return finish(true, true, "当前画面已在海边");
            }
        }
        if (!inland_locked_by_map && active_ && !grid_.empty() && options_.allow_initial_map_open && !has_map_anchor()) {
            // 有缓存地图且尚未完成 M 图锚定时，禁止仅凭单帧地平线视觉抢跑，先交由 Tier 2 锚定缓存地图。
            inland_locked_by_map = true;
        }
        if (!inland_locked_by_map && ocheck.horizon_ratio >= kHorizonOceanRatioThresh) {
            ensure_pitch_locked();
            if (ctx.should_stop()) return finish(false, false, "任务已停止");
            // 压满俯视后重抓帧复检：若是仰角蓝天/夜空，俯视后 horizon_ratio 与下屏海面均归零，跳过 Tier 1 直进 Tier 2。
            bool horizon_confirmed = true;
            if (auto pcap = ctx.frames->capture(); pcap.ok() && !pcap.value.empty()) {
                last_frame = std::move(pcap.value);
                const auto post_oc = evaluate_ocean_with_surf(
                    last_frame.view(), active_coastal_segmenter(ctx), ctx.mapper, &ctx);
                horizon_confirmed =
                    post_oc.arrived_at_coast() || (post_oc.horizon_ratio >= kHorizonOceanRatioThresh);
            }
            if (horizon_confirmed && !ctx.should_stop()) {
                bool stalled = false;
                const double walk_lim = std::min(2.2, std::max(0.25, deadline - ctx.clock->now_s()));
                if (guarded_walk_to_ocean(ctx, joy, active_ ? this : nullptr, walk_lim, stalled, last_frame)) {
                    return finish(true, true, "沿远海地平线直走已到达海边");
                }
                if (stalled && !ctx.should_stop() && !last_frame.empty()) {
                    const ImageView lv = last_frame.view();
                    const auto rec = ::petit::recover_from_accidental_dialogue(ctx, &joy, 12.0, true, &lv);
                    if (rec.was_blocked && rec.recovered) {
                        pitch_locked = pitch_locked || rec.relocked_pitch;
                    }
                }
                if (ctx.should_stop()) return finish(false, false, "任务已停止");
            }
        }
    }

    // Tier 2：缓存岛图快路径（开局仅锁一次俯视 -> 前探定真相机航向 -> Dijkstra 真实绕河选岸 -> 连续不抬指 A* + VO + 纠偏，见海即早停）。
    if (active_ && !grid_.empty() && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
        ensure_pitch_locked();
        if (timeout_s >= 8.0 || !pose_.pose().yaw_known) {
            (void)verify_camera_yaw_by_forward_probe(ctx, joy, /*allow_turn_retry=*/(timeout_s >= 10.0));
        }
        // 单次通用在线转镜灵敏度标定：当岛屿尚未标定 deg_per_camera_px 且预算充裕时，
        // 朝岛屿中心方向单向净转 360px（2×180px 无分段损耗）并前走 0.85s，以真实 M 图位移反推灵敏度并落盘。
        if (!ctx.should_stop() && has_map_anchor() && camera_yaw_verified_ &&
            pose_.pose().yaw_known && !calib_.yaw_calibrated &&
            meta_.flat_max_zoom && options_.allow_initial_map_open && !island_dir_.empty() &&
            timeout_s >= 60.0 && (deadline - ctx.clock->now_s()) >= 45.0) {
            const Pose2D a_pose = pose_.pose();
            const double yaw_a = a_pose.yaw_deg;
            const double to_center = normalize_angle_deg(
                std::atan2(grid_.width() * 0.5 - a_pose.x, -(grid_.height() * 0.5 - a_pose.y)) * kRadToDeg);
            const double turn_sign = (angle_diff_deg(to_center, yaw_a) >= 0.0) ? 1.0 : -1.0;
            const bool t1 = joy.drag_camera(turn_sign * 180.0, 0.0, 8, 0.025, /*resume_move=*/false);
            const bool t2 = t1 && !ctx.should_stop() &&
                            joy.drag_camera(turn_sign * 180.0, 0.0, 8, 0.025, /*resume_move=*/false);
            if (t2 && !ctx.should_stop()) {
                const double dpp_prior = effective_deg_per_camera_px(ctx.mapper ? ctx.mapper->frame_height() : 0);
                (void)record_yaw_delta(static_cast<float>(turn_sign * 360.0 * dpp_prior));
                constexpr double kCalibWalkS = 0.85;
                if (joy.step_move(-kNavPi * 0.5, 1.0, kCalibWalkS, /*release_after=*/true) && !ctx.should_stop()) {
                    const Image empty_c;
                    (void)record_motion(empty_c, empty_c, MotionCommand{kCalibWalkS, true, false, 0.0, 1.0, 0.0, true, 0.0, false});
                    reprobe_walk_s_ = 0.0;
                    reprobe_slow_walk_s_ = 0.0;
                    reprobe_sprint_s_ = 0.0;
                    reprobe_cam_drag_dx_ = 0.0;
                    reprobe_cam_drag_abs_dx_ = 0.0;
                    if (maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true)) {
                        const Pose2D b_pose = pose_.pose();
                        const double dx_ab = b_pose.x - a_pose.x;
                        const double dy_ab = b_pose.y - a_pose.y;
                        const double dist_ab = std::hypot(dx_ab, dy_ab);
                        if (dist_ab >= 2.5) {
                            const double yaw_b = normalize_angle_deg(std::atan2(dx_ab, -dy_ab) * kRadToDeg);
                            const double meas_dy = angle_diff_deg(yaw_b, yaw_a);
                            const double signed_dy = turn_sign * meas_dy;
                            if (signed_dy >= 35.0 && signed_dy <= 130.0) {
                                const double obs_dpp = std::clamp(signed_dy / 360.0, 0.12, 0.32);
                                // 使用阻尼 EMA 融合单次标定样本，避免单段短步斜坡/锚点抖动直接覆盖先验灵敏度。
                                const double exp_dy = turn_sign * 360.0 * dpp_prior;
                                const double meas_dy_clamped = turn_sign * obs_dpp * 360.0;
                                sanitize_calibration(calib_);
                                ema_update_calibration(calib_, 0.0, 0.0, exp_dy, meas_dy_clamped, 0.35, false);
                                calib_.yaw_calibrated = true;
                                sanitize_calibration(calib_);
                                ::petit::set_global_calibrated_deg_per_camera_px720(calib_.deg_per_camera_px);
                                (void)save_calibration(island_dir_ / "calibration.json", calib_);
                                pose_.reset(b_pose.x, b_pose.y, yaw_b, 0.15, 6.0, true, true);
                                reset_reprobe_calib_window(b_pose.x, b_pose.y, yaw_b, true, true);
                                camera_yaw_verified_ = true;
                                PETIT_DBG_LOG(ctx, "[NAV_YAW_CALIB] dx=" + std::to_string(turn_sign * 360.0) +
                                                       " dy=" + std::to_string(meas_dy) +
                                                       " dpp=" + std::to_string(calib_.deg_per_camera_px) +
                                                       " dist=" + std::to_string(dist_ab));
                            }
                        }
                    }
                }
            }
        }
        if (ctx.should_stop()) return finish(false, false, "任务已停止");
        if (!has_map_anchor() && options_.allow_initial_map_open && ctx.clock->now_s() + 4.0 < deadline) {
            (void)maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true);
        }
        if (ctx.should_stop()) return finish(false, false, "任务已停止");
        // 未能取得真实地图锚点时严禁从假中心 (W/2, H/2) 盲目执行缓存 A*，直接降级至 Tier 3 实时 M 图兜底。
        if (!has_map_anchor() && options_.allow_initial_map_open) {
            detail::emit_warn(ctx, "缓存岛图未能完成玩家重定位锚定，跳过假中心 A* 并转入 M 图兜底");
        } else {
        res.used_cached_map = true;
        int stall_streak = 0;
        int dir_switch_count = 0;
        int unreachable_shore_retries = 0;
        int blind_reached_retries = 0;
        int unconfirmed_reprobe_misses = 0;
        bool force_exit_tier2_unconfirmed = false;
        bool force_reprobe_next_coast_confirm = false;
        bool has_last_false_coast = false;
        Vec2d last_false_coast_xy{0.0, 0.0};
        int yaw_reverify_attempts = 0;
        bool has_outer_ocean_t2 = false;
        const std::vector<std::uint8_t> outer_ocean_mask_t2 =
            compute_outer_ocean_mask(grid_, &has_outer_ocean_t2);
        std::set<std::pair<int, int>> failed_shores;
        // 为 Tier 3 实时 M 图 360° 外海方位兜底严格保留 35% (<=28s) 预算（timeout>=10s 时始终生效），防止缓存假岸耗尽超时。
        const double tier3_reserve_s =
            (allow_uncached_map_fallback && timeout_s >= 10.0) ? std::min(28.0, timeout_s * 0.35) : 0.0;
        const double tier2_deadline = deadline - tier3_reserve_s;
        ::petit::MoveReleaseGuard tier2_move_guard(&joy);
        while (!ctx.should_stop() && ctx.clock->now_s() < tier2_deadline) {
            (void)poll_overrides();
            if (!pose_.pose().yaw_known && yaw_reverify_attempts < 2 &&
                ctx.clock->now_s() + 6.0 < tier2_deadline) {
                ++yaw_reverify_attempts;
                flush_held_motion(ctx, joy, /*release_after=*/true);
                (void)verify_camera_yaw_by_forward_probe(ctx, joy, /*allow_turn_retry=*/true);
                if (ctx.should_stop()) return finish(false, false, "任务已停止");
            }
            const Pose2D p = pose_.pose();
            auto goal = find_nearest_shore_tile_filtered(
                static_cast<float>(p.x), static_cast<float>(p.y), task_tag_,
                failed_shores.empty() ? nullptr : &failed_shores);
            if (!goal.has_value()) break;

            const auto path = plan_path_to(*goal, /*allow_cliff_jump=*/true);
            if (path.empty()) {
                // 单岸格因封边或局部孤立暂时无路时，拉黑该岸格周边尝试下一个候选海滩，避免 0 步踢出 Tier 2。
                for (int dy = -2; dy <= 2; ++dy) {
                    for (int dx = -2; dx <= 2; ++dx) {
                        failed_shores.insert({goal->gx + dx, goal->gy + dy});
                    }
                }
                if (++unreachable_shore_retries < 24) {
                    continue;
                }
                joy.release_move();
                publish_state("unreachable", *goal, {}, true, {}, "unreachable");
                break;
            }
            unreachable_shore_retries = 0;
            const double pre_step_goal_dist = std::hypot(goal->center_x() - p.x, goal->center_y() - p.y);

            Image cur_frame;
            const double rem_tier2_s = std::max(0.0, tier2_deadline - ctx.clock->now_s());
            if (rem_tier2_s < 1.2) break;
            const int step_budget = std::clamp(static_cast<int>((rem_tier2_s - 0.5) / 1.2), 1, 6);
            const bool reached = step_along_path(
                ctx, joy, last_frame, cur_frame, path, /*max_steps=*/step_budget, "to_coast", /*keep_holding=*/true,
                tier2_deadline);
            auto confirm_near_outer_ocean_or_reprobe = [&](std::string_view stage) -> bool {
                if (!has_map_anchor() || grid_.empty() || !options_.allow_initial_map_open) {
                    return true;
                }
                auto cell_elev_at = [&](double px, double py) -> int {
                    if (!grid_.has_elevation()) return 0;
                    const int gx = std::clamp(static_cast<int>(std::floor(px)), 0, std::max(0, grid_.width() - 1));
                    const int gy = std::clamp(static_cast<int>(std::floor(py)), 0, std::max(0, grid_.height() - 1));
                    return static_cast<int>(grid_.elevation_at(gx, gy));
                };
                const int pre_elev = cell_elev_at(pose_.pose().x, pose_.pose().y);
                const double pred_dist = nearest_outer_ocean_dist_tiles(
                    grid_, outer_ocean_mask_t2, has_outer_ocean_t2,
                    pose_.pose().x, pose_.pose().y, 18);
                // 仅当缓存高程处于低海岸 (elev<=1) 且步行距外海 <=6.5 格且定位置信度高时才免重定位放行。
                if (!force_reprobe_next_coast_confirm && pre_elev <= 1 &&
                    pose_.pose().sigma_xy < 2.2 && pred_dist <= 6.5) {
                    unconfirmed_reprobe_misses = 0;
                    return true;
                }
                if (ctx.clock->now_s() + 4.5 >= tier2_deadline) {
                    if (!force_reprobe_next_coast_confirm && pre_elev <= 1 &&
                        pred_dist <= 6.5 && pose_.pose().sigma_xy < 3.2) {
                        return true;
                    }
                    detail::emit_warn(
                        ctx, "实拍疑似见海（" + std::string(stage) +
                                 "）但距外海仍偏远且 Tier 2 预算不足以完成 M 图复核，转交 Tier 3 兜底");
                    force_exit_tier2_unconfirmed = true;
                    return false;
                }
                flush_held_motion(ctx, joy, /*release_after=*/true);
                const bool ok_rp = maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true);
                if (!ok_rp) {
                    ++unconfirmed_reprobe_misses;
                    detail::emit_warn(
                        ctx, "实拍疑似见海（" + std::string(stage) +
                                 "），但 M 图重定位未确认成功，拦截假到位（第 " +
                                 std::to_string(unconfirmed_reprobe_misses) + "/2 次）");
                    if (unconfirmed_reprobe_misses >= 2) {
                        force_exit_tier2_unconfirmed = true;
                    }
                    return false;
                }
                unconfirmed_reprobe_misses = 0;
                const int real_elev = cell_elev_at(pose_.pose().x, pose_.pose().y);
                const double real_dist = nearest_outer_ocean_dist_tiles(
                    grid_, outer_ocean_mask_t2, has_outer_ocean_t2,
                    pose_.pose().x, pose_.pose().y, 18);
                if (real_elev >= 2 || real_dist > 6.5) {
                    force_reprobe_next_coast_confirm = true;
                    const double rx = pose_.pose().x;
                    const double ry = pose_.pose().y;
                    if (has_last_false_coast &&
                        std::hypot(rx - last_false_coast_xy.x, ry - last_false_coast_xy.y) < 3.0) {
                        // 同一受阻悬崖/暗渠位置二次拦截：封堵前方 1 格边与当前目标岸格附近，迫使 A* 绕道开阔真海滩！
                        const int gx = static_cast<int>(std::floor(rx));
                        const int gy = static_cast<int>(std::floor(ry));
                        const double yr = pose_.pose().yaw_deg * kDegToRad;
                        const int fx = static_cast<int>(std::lround(std::sin(yr)));
                        const int fy = static_cast<int>(std::lround(-std::cos(yr)));
                        if ((fx != 0 || fy != 0) && grid_.in_bounds(gx, gy) && grid_.in_bounds(gx + fx, gy + fy)) {
                            const GridEdge block_e{gx, gy, gx + fx, gy + fy};
                            (void)grid_.record_jump_failure(block_e);
                            (void)grid_.record_jump_failure(block_e);
                        }
                        for (int dy = -2; dy <= 2; ++dy) {
                            for (int dx = -2; dx <= 2; ++dx) {
                                if (grid_.in_bounds(goal->gx + dx, goal->gy + dy)) {
                                    failed_shores.insert({goal->gx + dx, goal->gy + dy});
                                }
                            }
                        }
                        detail::emit_warn(ctx, "同一受阻位置重复拦截假见海，已封堵前方边并改选其他开阔海滩");
                    }
                    has_last_false_coast = true;
                    last_false_coast_xy = {rx, ry};
                    detail::emit_warn(
                        ctx, "实拍疑似见海（" + std::string(stage) +
                                 "），但 M 图真值仍在高台或距外海偏远（elev=" + std::to_string(real_elev) +
                                 ", dist=" + std::to_string(real_dist) +
                                 " 格），拦截假到达并续跑 A*");
                    return false;
                }
                force_reprobe_next_coast_confirm = false;
                has_last_false_coast = false;
                return true;
            };
            bool blocked_false_coast_confirm = false;
            if (!cur_frame.empty()) {
                last_frame = std::move(cur_frame);
                const bool inland_mid_route =
                    has_map_anchor() && !grid_.empty() && pose_.pose().sigma_xy <= 6.0 &&
                    nearest_outer_ocean_dist_tiles(grid_, outer_ocean_mask_t2, has_outer_ocean_t2,
                                                   pose_.pose().x, pose_.pose().y, 18) > 10.0;
                const auto ocheck = evaluate_ocean_with_surf(
                    last_frame.view(), active_coastal_segmenter(ctx), ctx.mapper, &ctx);
                // 若实拍已清晰呈现大片开阔深海（ocean>=25% 且 raw_deep>=15%，排除天空/雪地），
                // 严禁被可能漂移的死算内陆标记直接静默屏蔽，交由 confirm_near_outer_ocean_or_reprobe 做 M 图真值复核（仍严防高崖假到位）。
                const bool strong_open_ocean =
                    (ocheck.effective_ratio >= 0.25 && ocheck.raw_deep_ratio >= 0.15 &&
                     !ocheck.is_sky_only && !ocheck.is_snow_false_positive);
                if ((!inland_mid_route || strong_open_ocean) && ocheck.arrived_at_coast()) {
                    if (confirm_near_outer_ocean_or_reprobe("mid_route")) {
                        return finish(true, true, "经由缓存岛图 A* 导航已见海到位");
                    }
                    blocked_false_coast_confirm = true;
                }
                if (!blocked_false_coast_confirm && ocheck.horizon_ratio >= kHorizonOceanRatioThresh &&
                    std::hypot(goal->center_x() - pose_.pose().x, goal->center_y() - pose_.pose().y) <= 3.0) {
                    flush_held_motion(ctx, joy, /*release_after=*/true);
                    bool st_h = false;
                    if (guarded_walk_to_ocean(ctx, joy, this,
                                              std::min(2.2, std::max(0.25, deadline - ctx.clock->now_s())),
                                              st_h, last_frame)) {
                        if (confirm_near_outer_ocean_or_reprobe("horizon_walk")) {
                            return finish(true, true, "经由缓存岛图接近并直走入海边视野");
                        }
                        blocked_false_coast_confirm = true;
                    }
                }
            }
            if (ctx.should_stop()) return finish(false, false, "任务已停止");
            if (force_exit_tier2_unconfirmed) {
                break;
            }
            if (blocked_false_coast_confirm) {
                continue;
            }

            if (reached) {
                joy.release_move();
                // 已抵达目标海边瓦片：若当前朝向背海，先转向邻接外海格方向，再用实拍帧严格确认真正见海。
                for (int d = 0; d < 8 && !ctx.should_stop(); ++d) {
                    const int nx = goal->gx + kDx8[d];
                    const int ny = goal->gy + kDy8[d];
                    if (grid_.in_bounds(nx, ny) && grid_.cell_kind(nx, ny) == GridCellKind::WaterDeep) {
                        const double sea_yaw = normalize_angle_deg(std::atan2(static_cast<double>(kDx8[d]),
                                                                              -static_cast<double>(kDy8[d])) * kRadToDeg);
                        const double diff = angle_diff_deg(sea_yaw, pose_.pose().yaw_deg);
                        if (std::abs(diff) > 25.0 && !ctx.should_stop()) {
                            turn_camera_smooth(ctx, joy, this, diff, calib_.deg_per_camera_px);
                        }
                        break;
                    }
                }
                if (ctx.should_stop()) return finish(false, false, "任务已停止");

                if (auto verify_cap = ctx.frames->capture(); verify_cap.ok() && !verify_cap.value.empty()) {
                    last_frame = std::move(verify_cap.value);
                }
                auto ocheck = last_frame.empty()
                                  ? SurfAwareOceanCheck{}
                                  : evaluate_ocean_with_surf(
                                        last_frame.view(), active_coastal_segmenter(ctx), ctx.mapper, &ctx);
                // 刚抵沙滩干沙边或崖边草地时海面可能尚未进入俯视视野（或仅露在画面上缘），
                // 先朝外海方向带自动跳跃直走最多 3.5s 贴近浪线再复测，绝不未迈最后两步就拉黑真岸格重开大地图。
                if (!ocheck.arrived_at_coast() && !ctx.should_stop()) {
                    bool st_near = false;
                    (void)guarded_walk_to_ocean(
                        ctx, joy, this, std::min(3.5, std::max(0.35, deadline - ctx.clock->now_s())),
                        st_near, last_frame);
                    if (!last_frame.empty()) {
                        ocheck = evaluate_ocean_with_surf(
                            last_frame.view(), active_coastal_segmenter(ctx), ctx.mapper, &ctx);
                    }
                }
                if (!ocheck.is_snow_false_positive &&
                    (ocheck.effective_ratio >= 0.045 ||
                     (!ocheck.is_sky_only &&
                      (ocheck.raw_deep_ratio >= 0.030 || ocheck.tidal_ratio >= 0.08 ||
                       (ocheck.horizon_ratio >= 0.06 && ocheck.raw_deep_ratio >= 0.02))))) {
                    if (confirm_near_outer_ocean_or_reprobe("reached")) {
                        return finish(true, true, "已通过缓存岛图抵达并实拍确认海边");
                    }
                    if (force_exit_tier2_unconfirmed) {
                        break;
                    }
                    continue;
                }

                // 假到位守卫：开环死算以为走到岸边但实拍完全未见海面，
                // 将当前假岸格及其 Chebyshev 半径 <= 3 格全部拉黑并强制开 M 图纠偏，转选真正开阔可达的大沙滩！
                ++blind_reached_retries;
                for (int dy = -3; dy <= 3; ++dy) {
                    for (int dx = -3; dx <= 3; ++dx) {
                        const int fx = goal->gx + dx;
                        const int fy = goal->gy + dy;
                        if (grid_.in_bounds(fx, fy)) {
                            failed_shores.insert({fx, fy});
                        }
                    }
                }
                detail::emit_warn(ctx, "缓存岛图死算到达岸格(" + std::to_string(goal->gx) + "," +
                                           std::to_string(goal->gy) + ")但实拍未见海面（ocean=" +
                                           std::to_string(ocheck.effective_ratio) +
                                           "），拉黑该假岸并触发 M 图强制纠偏改选开阔沙滩（第 " +
                                           std::to_string(blind_reached_retries) + "/2 次）");
                if (blind_reached_retries >= 2) {
                    break;
                }
                if (ctx.clock->now_s() + 3.0 >= tier2_deadline) {
                    break;
                }
                const bool reprobed =
                    maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true);
                if (ctx.should_stop()) return finish(false, false, "任务已停止");
                if (!reprobed) {
                    break;
                }
                stall_.reset();
                stall_streak = 0;
                continue;
            }

            if (stall_.is_stalled()) {
                joy.release_move();
                if (!last_frame.empty()) {
                    const double rem_dlg = tier2_deadline - ctx.clock->now_s();
                    if (rem_dlg < 0.5) {
                        break;
                    }
                    const ImageView lv = last_frame.view();
                    const auto rec = ::petit::recover_from_accidental_dialogue(
                        ctx, &joy, std::min(12.0, rem_dlg), true, &lv);
                    if (rec.was_blocked) {
                        if (!rec.recovered || ctx.should_stop()) {
                            return finish(false, false, "误触发对话自愈失败或已停止");
                        }
                        stall_.reset();
                        stall_streak = 0;
                        continue;
                    }
                }
                ++stall_streak;
                const bool jump_ready =
                    options_.auto_jump_on_prompt &&
                    !last_frame.empty() && ctx.mapper != nullptr &&
                    ::petit::JumpPromptDetector::is_visible(last_frame.view(), *ctx.mapper);
                // 画面无跳跃按钮时立即封禁前方受阻边并累计障碍自学习（仅在 step_along_path 尚未封该边时计一次，防重复计数）。
                if (!jump_ready && !path.empty() && !grid_.empty()) {
                    const Pose2D sp = pose_.pose();
                    const int sgx = std::clamp(static_cast<int>(std::floor(sp.x)), 0, std::max(0, grid_.width() - 1));
                    const int sgy = std::clamp(static_cast<int>(std::floor(sp.y)), 0, std::max(0, grid_.height() - 1));
                    std::size_t best_i = 0;
                    double best_d2 = std::numeric_limits<double>::infinity();
                    for (std::size_t i = 0; i < path.size(); ++i) {
                        const double ddx = path[i].center_x() - sp.x;
                        const double ddy = path[i].center_y() - sp.y;
                        const double d2 = ddx * ddx + ddy * ddy;
                        if (d2 < best_d2) {
                            best_d2 = d2;
                            best_i = i;
                        }
                    }
                    const std::size_t next_i = (best_i + 1u < path.size()) ? (best_i + 1u) : best_i;
                    const int tx = path[next_i].gx;
                    const int ty = path[next_i].gy;
                    if (tx != sgx || ty != sgy) {
                        const int adx = (tx > sgx) ? 1 : ((tx < sgx) ? -1 : 0);
                        const int ady = (ty > sgy) ? 1 : ((ty < sgy) ? -1 : 0);
                        const GridEdge fwd_edge{sgx, sgy, sgx + adx, sgy + ady};
                        const GridEdge step_edge{sgx, sgy, tx, ty};
                        if (grid_.in_bounds(fwd_edge.x1, fwd_edge.y1) &&
                            !grid_.is_edge_blacklisted(fwd_edge) &&
                            !grid_.is_edge_blacklisted(step_edge)) {
                            (void)grid_.blacklist_edge(fwd_edge);
                            (void)grid_.blacklist_edge(step_edge);
                            (void)learn_flat_obstacle_cell(ctx, fwd_edge.x1, fwd_edge.y1);
                        }
                    }
                }
                const bool did_reprobe =
                    (ctx.clock->now_s() + 2.5 < tier2_deadline) ? maybe_reprobe(ctx, true, false) : false;
                if (!did_reprobe && !ctx.should_stop()) {
                    if (jump_ready) {
                        (void)joy.push(-VirtualJoystick::kPi * 0.5, 1.0);
                        (void)joy.tap_slot("jump_button", 0.05, /*resume_move=*/true);
                        if (!ctx.should_stop()) {
                            (void)joy.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 0.35, true);
                        }
                    } else {
                        // 无跳跃按钮受阻：先短退步再侧移脱身，下轮 A* 立刻改走绕行路径。
                        (void)joy.step_move(VirtualJoystick::kPi * 0.5, 0.90, 0.36, true);
                        if (!ctx.should_stop()) {
                            const double side_ang = ((stall_streak % 2) == 1) ? 0.0 : VirtualJoystick::kPi;
                            (void)joy.step_move(side_ang, 1.0, 0.52, true);
                        }
                    }
                }
                stall_.reset();
                if (stall_streak >= 3) {
                    // 同一方向连续受阻 3 次：屏蔽当前目标岸点周边（±10 格）及失败方位角 ±40° 扇区内的全部候选岸格，
                    // 立刻切换至另一方向海岸，绝不清零 failed_shores 重复撞墙。
                    const Pose2D sp = pose_.pose();
                    const double fail_bearing_deg =
                        std::atan2(goal->center_x() - sp.x, -(goal->center_y() - sp.y)) *
                        (180.0 / 3.14159265358979323846);
                    const int gw = grid_.width();
                    const int gh = grid_.height();
                    for (int gy = 0; gy < gh; ++gy) {
                        for (int gx = 0; gx < gw; ++gx) {
                            const GridCellKind ck = grid_.cell_kind(gx, gy);
                            if (ck != GridCellKind::Walkable && ck != GridCellKind::Bridge) continue;
                            const bool near_goal =
                                std::abs(gx - goal->gx) <= 10 && std::abs(gy - goal->gy) <= 10;
                            const double dx = (static_cast<double>(gx) + 0.5) - sp.x;
                            const double dy = (static_cast<double>(gy) + 0.5) - sp.y;
                            const double dist = std::hypot(dx, dy);
                            const double bearing =
                                std::atan2(dx, -dy) * (180.0 / 3.14159265358979323846);
                            const bool in_sector =
                                dist >= 2.0 && std::abs(angle_diff_deg(bearing, fail_bearing_deg)) <= 40.0;
                            if (!near_goal && !in_sector) continue;
                            bool is_shore = false;
                            for (int d = 0; d < 8; ++d) {
                                const int nx = gx + grid_detail::kGridDx8[d];
                                const int ny = gy + grid_detail::kGridDy8[d];
                                if (!grid_.in_bounds(nx, ny)) continue;
                                if (has_outer_ocean_t2) {
                                    if (outer_ocean_mask_t2[static_cast<std::size_t>(ny * gw + nx)] != 0u) {
                                        is_shore = true;
                                        break;
                                    }
                                } else if (grid_.cell_kind(nx, ny) == GridCellKind::WaterDeep) {
                                    is_shore = true;
                                    break;
                                }
                            }
                            if (is_shore) {
                                failed_shores.insert({gx, gy});
                            }
                        }
                    }
                    failed_shores.insert({goal->gx, goal->gy});
                    ++dir_switch_count;
                    stall_streak = 0;
                    detail::emit_warn(
                        ctx,
                        "同一方向连续受阻 3 次（方位 " +
                            std::to_string(static_cast<int>(std::lround(fail_bearing_deg))) +
                            "°），屏蔽该方向 ±40° 海岸扇区并改换另一方向（第 " +
                            std::to_string(dir_switch_count) + "/3 次换向）");
                    if (dir_switch_count >= 3) {
                        if (options_.unstuck.enable_visit_unstuck &&
                            ctx.clock->now_s() + 6.0 < tier2_deadline && !ctx.should_stop()) {
                            const auto ur = ::petit::try_unstuck_recovery(
                                ctx, &joy, this, options_.unstuck, unstuck_state_);
                            if (ur.recovered && !ctx.should_stop()) {
                                stall_.reset();
                                stall_streak = 0;
                                dir_switch_count = 0;
                                (void)::petit::lock_top_down_pitch(ctx, joy);
                                continue;
                            }
                        }
                        break;
                    }
                    continue;
                }
            } else {
                const Pose2D after_sp = pose_.pose();
                const double post_step_goal_dist =
                    std::hypot(goal->center_x() - after_sp.x, goal->center_y() - after_sp.y);
                // 仅在真正朝当前目标海岸推进 >= 2.5 格时清零方向卡滞连击，避免贴墙横移冲淡 3 次换向判定。
                if ((pre_step_goal_dist - post_step_goal_dist) >= 2.5) {
                    stall_streak = 0;
                }
                // 仅当确实到期需开图时再结算并松杆，避免常规循环无谓中断连续推杆；
                // 里程与间隔阈值统一受「寻路检查点密度（低/中/高）」控制：高精度可选低密度少开图，复杂地形可选高密度。
                const double now_s = ctx.clock->now_s();
                const double coast_reprobe_gap_s = std::max(4.0, options_.min_reprobe_interval_s);
                const double long_leg_tiles = std::max(10.0, options_.long_leg_reprobe_tiles);
                const bool long_leg_due =
                    (reprobe_pred_dist_tiles_ >= long_leg_tiles) &&
                    ((now_s - last_reprobe_s_) + 1e-9 >= coast_reprobe_gap_s);
                const bool reprobe_due =
                    (now_s + 4.5 < tier2_deadline) &&
                    (long_leg_due ||
                     (((now_s - last_reprobe_s_) + 1e-9 >= coast_reprobe_gap_s) &&
                      reprobe_policy_.should_reprobe({pose_.pose().sigma_xy, events_since_reprobe_,
                                                      consecutive_jump_fails_, false, false})));
                if (reprobe_due) {
                    flush_held_motion(ctx, joy, /*release_after=*/true);
                    (void)maybe_reprobe(ctx, false, false, /*force=*/long_leg_due);
                }
            }
        }
        flush_held_motion(ctx, joy, /*release_after=*/true);
        }
    }

    // Tier 3：无缓存 M 图 360° 外海方位兜底（开图前自愈对话 -> RAII 关图守卫 -> 关图后锁俯视 -> 分段守卫行进+侧绕脱困）。
    if (allow_uncached_map_fallback && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
        stall_.reset();
        res.used_uncached_map_fallback = true;
        double est_yaw = active_ ? pose_.pose().yaw_deg : 0.0;
        const double deg_per_px = active_
                                      ? effective_deg_per_camera_px(ctx.mapper ? ctx.mapper->frame_height() : 0)
                                      : joy.effective_deg_per_camera_px720();
        int flank_sign = 1;

        for (int leg = 0; leg < 4 && !ctx.should_stop() && ctx.clock->now_s() < deadline; ++leg) {
            joy.release_all();
            {
                const ImageView lv = last_frame.empty() ? ImageView{} : last_frame.view();
                const auto rec = ::petit::recover_from_accidental_dialogue(
                    ctx, &joy, 12.0, /*relock_pitch_after=*/false, lv.empty() ? nullptr : &lv);
                if (rec.was_blocked && (!rec.recovered || ctx.should_stop())) {
                    return finish(false, false, "开图前对话自愈失败或已停止");
                }
            }

            std::optional<double> coast_bearing;
            bool opened = open_mobile_map(ctx);
            if (!opened) {
                return finish(false, false, "无缓存返海兜底：打开大地图失败");
            }
            {
                MapOverlayGuard close_guard(ctx);
                if (!ensure_min_map_zoom(ctx, options_.assume_min_zoom, options_.manual_zoom_grace_s)) {
                    return finish(false, false, "无缓存返海兜底：地图缩放中止");
                }
                const auto name_cb = make_name_ocr_cb(ctx);
                const auto full_cb = make_full_ocr_cb(ctx);
                const int fw = ctx.mapper->frame_width();
                const int fh = ctx.mapper->frame_height();

                Image map_frame;
                AdaptivePlayerLocateResult loc{};
                if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
                    map_frame = std::move(cap.value);
                    loc = locate_player_adaptive(map_frame.view(), name_cb, full_cb,
                                                 calib_.self_player_name, {}, calib_.arrow_foot_offset_px);
                    // 离屏小箭头顺向最多追 3 步找回玩家视口。
                    for (int af = 0; af < 3 && !loc.found && loc.offscreen && !loc.offscreen_hits.empty() && !ctx.should_stop(); ++af) {
                        const MapSwipeCmd sw = compute_offscreen_follow_swipe(loc.offscreen_hits.front().dir_xy, fw, fh);
                        (void)ctx.touch->swipe(sw.from.x, sw.from.y, sw.to.x, sw.to.y, sw.duration_ms, 0);
                        sleep_interruptible(ctx, 0.25);
                        if (auto nc = ctx.frames->capture(); nc.ok() && !nc.value.empty()) {
                            map_frame = std::move(nc.value);
                            loc = locate_player_adaptive(map_frame.view(), name_cb, full_cb,
                                                         calib_.self_player_name, {}, calib_.arrow_foot_offset_px);
                        }
                    }
                }
                if (!map_frame.empty()) {
                    const Vec2d player_px = loc.found ? loc.player.foot_px
                                                      : Vec2d{map_frame.width() * 0.5, map_frame.height() * 0.5};
                    if (active_ && pose_.pose().yaw_known) {
                        // 已知真实相机航向时（经前探/位移反推锁定），严禁被后退脱困翻转后的身体橙箭头覆写。
                        est_yaw = pose_.pose().yaw_deg;
                    } else if (loc.found && loc.player.yaw_known) {
                        est_yaw = loc.player.yaw_deg;
                    }
                    coast_bearing = find_nearest_map_coast_bearing(map_frame.view(), player_px);
                }
            } // RAII 关闭大地图（(1212, 46)，严禁 keyevent 4）

            if (ctx.should_stop()) return finish(false, false, "任务已停止");
            (void)::petit::lock_top_down_pitch(ctx, joy);
            if (ctx.should_stop()) return finish(false, false, "任务已停止");
            if (!coast_bearing.has_value()) {
                return finish(true, false, "M 图当前视口未检测到外海环岸（可能位于大岛腹地）");
            }

            const double turn_deg = angle_diff_deg(*coast_bearing, est_yaw);
            if (std::abs(turn_deg) >= 8.0) {
                turn_camera_smooth(ctx, joy, active_ ? this : nullptr, turn_deg, deg_per_px);
                est_yaw = *coast_bearing;
            }
            if (ctx.should_stop()) return finish(false, false, "任务已停止");

            // 多段守卫直行（<= 3.8s/段），见海立即停步，卡死先排查误触对话再侧绕脱困。
            stall_.reset();
            bool stalled = false;
            const double walk_s = std::min(3.8, std::max(0.30, deadline - ctx.clock->now_s()));
            if (guarded_walk_to_ocean(ctx, joy, active_ ? this : nullptr, walk_s, stalled, last_frame)) {
                return finish(true, true, "经由 M 图 360° 外海方位兜底成功抵达海边");
            }
            if (ctx.should_stop()) return finish(false, false, "任务已停止");

            if (stalled && !ctx.should_stop() && ctx.clock->now_s() < deadline) {
                if (!last_frame.empty()) {
                    const ImageView lv = last_frame.view();
                    const auto rec = ::petit::recover_from_accidental_dialogue(ctx, &joy, 12.0, true, &lv);
                    if (rec.was_blocked && rec.recovered) {
                        stall_.reset();
                        continue;
                    }
                }
                (void)joy.step_move(VirtualJoystick::kPi * 0.5, 0.9, 0.35, true);
                if (ctx.should_stop()) return finish(false, false, "任务已停止");
                const double flank_deg = 55.0 * static_cast<double>(flank_sign);
                flank_sign = -flank_sign;
                turn_camera_smooth(ctx, joy, active_ ? this : nullptr, flank_deg, deg_per_px);
                if (ctx.should_stop()) return finish(false, false, "任务已停止");
                est_yaw = normalize_angle_deg(est_yaw + flank_deg);
                stall_.reset();
                bool st2 = false;
                if (guarded_walk_to_ocean(ctx, joy, active_ ? this : nullptr,
                                          std::min(0.85, std::max(0.20, deadline - ctx.clock->now_s())),
                                          st2, last_frame)) {
                    return finish(true, true, "侧绕脱困后成功抵达海边");
                }
                if (ctx.should_stop()) return finish(false, false, "任务已停止");
            }
        }
    }

    return finish(true, false, "返海寻路超时或未见海边");
}

CoastNavResult navigate_to_coast_unified(TaskContext& ctx,
                                         const NavSessionOptions& opt,
                                         double timeout_s,
                                         bool allow_uncached_map_fallback) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        CoastNavResult r{};
        r.ok = false;
        r.message = "navigate_to_coast_unified 缺少核心上下文";
        return r;
    }
    if (ctx.should_stop()) {
        CoastNavResult r{};
        r.ok = false;
        r.message = "任务已停止";
        return r;
    }

    // 快速首帧零触控海边判定：当前已见开阔海面且无弹窗时直接到位，不无谓开 M 图或建图。
    if (!opt.use_cached_map) {
        NavSession nav;
        NavIdleGuard idle_guard{&nav};
        VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);
        return nav.navigate_to_coast(ctx, joy, timeout_s, allow_uncached_map_fallback);
    }

    const double started = ctx.clock->now_s();
    if (auto cap = ctx.frames->capture(); cap.ok() && !cap.value.empty()) {
        Image first_frame = std::move(cap.value);
        const ImageView fv0 = first_frame.view();
        const auto rec = ::petit::recover_from_accidental_dialogue(
            ctx, nullptr, 12.0, /*relock_pitch_after=*/false, &fv0);
        if (ctx.should_stop()) {
            CoastNavResult r{};
            r.ok = false;
            r.elapsed_s = ctx.clock->now_s() - started;
            r.message = "任务已停止";
            return r;
        }
        if (rec.was_blocked && rec.recovered) {
            if (auto cap2 = ctx.frames->capture(); cap2.ok() && !cap2.value.empty()) {
                first_frame = std::move(cap2.value);
            }
        }
        const auto ocheck = evaluate_ocean_with_surf(
            first_frame.view(), active_coastal_segmenter(ctx), ctx.mapper, &ctx);
        PETIT_DBG_LOG(ctx, "[NAV_COAST_SEG] stage=unified_precheck coastal=" +
                               std::string(ocheck.used_coastal_seg_onnx ? "onnx" : "hsv") +
                               " beach=" + (ocheck.used_beach_seg_onnx ? "1" : "0") +
                               " ocean=" + std::to_string(ocheck.effective_ratio) +
                               " deep=" + std::to_string(ocheck.raw_deep_ratio) +
                               " tidal=" + std::to_string(ocheck.tidal_ratio) +
                               " horizon=" + std::to_string(ocheck.horizon_ratio));
        // 若磁盘已有缓存岛图且允许开图，始终交由下游 NavSession 核验真实拓扑海滩距离（仅 ~3s 零建图开销），
        // 彻底杜绝站在雪崖高台隔护城河远眺大海（Run 18c: ocean=0.334, beach=0）在未锚定前误报到位；
        // 无缓存岛图时结合 evaluate_ocean_with_surf 内置雪崖/绿河道前景防假海守卫，保留纯沙滩零触控快路径。
        const bool has_cached_island = !list_cached_island_ids(resolve_pi_root(ctx, opt.pi_root)).empty();
        const bool close_beach_view =
            !ocheck.is_sky_only && !ocheck.is_snow_false_positive &&
            ocheck.effective_ratio >= 0.28 &&
            ocheck.lower_ocean_ratio >= 0.15 && ocheck.ahead_corridor_water >= 0.35;
        if (ocheck.arrived_at_coast() &&
            (!opt.allow_initial_map_open || (!has_cached_island && close_beach_view))) {
            CoastNavResult r{};
            r.ok = true;
            r.arrived = true;
            r.elapsed_s = ctx.clock->now_s() - started;
            r.message = "当前画面已在海边，无需建图或寻路";
            return r;
        }
    }

    NavSession nav;
    bool auto_init_attempted = false;
    (void)::petit::ensure_island_map_ready(
        ctx, nav, "navigate_to_coast", opt, /*require_valid_ocean=*/true, &auto_init_attempted);
    NavIdleGuard idle_guard{&nav};
    VirtualJoystick joy(*ctx.touch, *ctx.mapper, *ctx.clock);
    return nav.navigate_to_coast(ctx, joy, timeout_s, allow_uncached_map_fallback);
}

double stick_angle_to_rel_deg(double stick_angle_rad) noexcept {
    return normalize_angle_deg((stick_angle_rad + VirtualJoystick::kPi * 0.5) * kRadToDeg);
}

void record_cam_drag_yaw(NavSession& nav, double dx_720) {
    if (!nav.active() || dx_720 == 0.0 || !std::isfinite(dx_720)) return;
    const double deg_per_px = nav.effective_deg_per_camera_px();
    (void)nav.record_yaw_delta(static_cast<float>(dx_720 * deg_per_px));
}

void record_kinematic_step(NavSession& nav, double stick_angle_rad, double mag, double dur_s) {
    if (!nav.active() || dur_s <= 0.0) return;
    const Image empty;
    MotionCommand cmd{};
    cmd.dt_s = dur_s;
    cmd.moving = true;
    cmd.move_rel_deg = stick_angle_to_rel_deg(stick_angle_rad);
    cmd.move_magnitude = mag;
    (void)nav.record_motion(empty, empty, cmd);
}

// 地图缓存岸边/区域回归：先按策略限频闭环纠偏，再寻路至最近允许岸边格（无岸边格则退回最近允许格）。
bool try_nav_shore_recovery(TaskContext& ctx, VirtualJoystick& stick, NavSession& nav,
                            const Image& cur_frame, Image& out_frame,
                            std::string_view task_tag, bool stalled, bool target_missing,
                            bool out_of_zone_only, int& io_stall_attempts, bool& out_arrived) {
    out_arrived = false;
    if (!nav.active() || ctx.should_stop()) return false;
    stick.release_move();
    if (!cur_frame.empty()) {
        const ImageView cv = cur_frame.view();
        const auto rec = ::petit::recover_from_accidental_dialogue(ctx, &stick, 12.0, true, &cv);
        if (rec.was_blocked) {
            io_stall_attempts = 0;
            return true;
        }
    }
    const int before_maps = nav.map_open_count();
    (void)nav.maybe_reprobe(ctx, stalled, target_missing);
    if (nav.map_open_count() > before_maps && !ctx.should_stop()) {
        (void)::petit::lock_top_down_pitch(ctx, stick);
    }
    if (ctx.should_stop()) return true;

    const Pose2D pose = nav.pose();
    const bool still_out_of_zone =
        nav.has_zone_constraints(task_tag) &&
        !nav.is_point_allowed(static_cast<float>(pose.x), static_cast<float>(pose.y), task_tag);
    if (out_of_zone_only && !still_out_of_zone) {
        io_stall_attempts = 0;
        return false;
    }
    if (io_stall_attempts >= 3) return false;

    auto goal = nav.find_nearest_shore_tile(static_cast<float>(pose.x), static_cast<float>(pose.y), task_tag);
    if (!goal.has_value()) {
        goal = nav.find_nearest_allowed_tile(static_cast<float>(pose.x), static_cast<float>(pose.y), task_tag);
    }
    if (!goal.has_value()) return false;

    const double before_dist = std::hypot(goal->center_x() - pose.x, goal->center_y() - pose.y);
    if (before_dist <= kArrivalRadiusTiles) {
        if (!still_out_of_zone) return false;
        const double desired_yaw =
            normalize_angle_deg(std::atan2(goal->center_x() - pose.x, -(goal->center_y() - pose.y)) * kRadToDeg);
        const double move_rel = angle_diff_deg(desired_yaw, pose.yaw_deg);
        const double stick_ang = (-VirtualJoystick::kPi * 0.5) + move_rel * kDegToRad;
        const double step_dt = std::clamp(before_dist / std::max(0.5, nav.calibration().v_walk), 0.10, 0.25);
        nav.publish_state("return_shore", *goal, {*goal}, false);
        (void)stick.step_move(stick_ang, 1.0, step_dt, true);
        record_kinematic_step(nav, stick_ang, 1.0, step_dt);
        out_frame = {};
        const Pose2D after_p = nav.pose();
        out_arrived = nav.is_point_allowed(static_cast<float>(after_p.x), static_cast<float>(after_p.y), task_tag);
        if (out_arrived ||
            (before_dist - std::hypot(goal->center_x() - after_p.x, goal->center_y() - after_p.y)) >= 0.15) {
            io_stall_attempts = 0;
        } else {
            ++io_stall_attempts;
        }
        return true;
    }

    const auto path = nav.plan_path_to(*goal);
    if (path.empty()) return false;
    if (&cur_frame != &out_frame) out_frame = {};
    out_arrived = nav.step_along_path(ctx, stick, cur_frame, out_frame, path, /*max_steps=*/4, "return_shore");
    const Pose2D after_p = nav.pose();
    const double after_dist = std::hypot(goal->center_x() - after_p.x, goal->center_y() - after_p.y);
    if (out_arrived || (!nav.is_stalled() && (before_dist - after_dist) >= 0.20)) {
        io_stall_attempts = 0;
    } else {
        ++io_stall_attempts;
    }
    return true;
}

} // namespace petit::nav
