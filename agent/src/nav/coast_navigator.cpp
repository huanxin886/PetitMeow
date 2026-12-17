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

#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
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

bool ieq_ascii(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto ca = static_cast<unsigned char>(a[i]);
        const auto cb = static_cast<unsigned char>(b[i]);
        const auto la = (ca >= 'A' && ca <= 'Z') ? (ca - 'A' + 'a') : ca;
        const auto lb = (cb >= 'A' && cb <= 'Z') ? (cb - 'A' + 'a') : cb;
        if (la != lb) return false;
    }
    return true;
}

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

bool has_neighbor_kind8(const WeightedTraversableGrid& grid, int gx, int gy, GridCellKind kind) {
    for (int d = 0; d < 8; ++d) {
        const int nx = gx + kDx8[d];
        const int ny = gy + kDy8[d];
        if (grid.in_bounds(nx, ny) && grid.cell_kind(nx, ny) == kind) return true;
    }
    return false;
}

std::pair<bool, bool> check_adj_outer_ocean(const WeightedTraversableGrid& grid,
                                            const std::vector<std::uint8_t>& outer,
                                            int gx,
                                            int gy) {
    const int w = grid.width();
    bool adj8 = false;
    for (int d = 0; d < 8; ++d) {
        const int nx = gx + kDx8[d];
        const int ny = gy + kDy8[d];
        if (grid.in_bounds(nx, ny) && outer[static_cast<std::size_t>(ny * w + nx)] != 0) {
            if (d < 4) return {true, true};
            adj8 = true;
        }
    }
    return {adj8, false};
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

class LocalMapCloseGuard {
public:
    explicit LocalMapCloseGuard(TaskContext& ctx) noexcept : ctx_(&ctx) {}
    ~LocalMapCloseGuard() noexcept { close(); }
    LocalMapCloseGuard(const LocalMapCloseGuard&) = delete;
    LocalMapCloseGuard& operator=(const LocalMapCloseGuard&) = delete;

    void close() noexcept {
        if (ctx_ != nullptr) {
            try {
                (void)close_mobile_map(*ctx_);
            } catch (...) {
            }
            ctx_ = nullptr;
        }
    }

private:
    TaskContext* ctx_ = nullptr;
};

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
    double rem = normalize_angle_deg(delta_deg);
    for (int i = 0; i < 6 && std::abs(rem) >= 4.0 && !ctx.should_stop(); ++i) {
        const double step_px = std::clamp(rem / dpp, -180.0, 180.0);
        if (std::abs(step_px) < 4.0) break;
        (void)joy.drag_camera(step_px, 0.0, 8, 0.025, false);
        const double applied = step_px * dpp;
        if (nav != nullptr && nav->active()) {
            (void)nav->record_yaw_delta(static_cast<float>(applied));
        }
        rem -= applied;
        if (std::abs(rem) >= 4.0 && !ctx.should_stop()) {
            sleep_interruptible(ctx, 0.12);
        }
    }
}

const CoastalSegmenterAI* active_coastal_segmenter(const TaskContext& ctx) noexcept {
    return (ctx.coastal_ai && ctx.coastal_ai->segmenter.ready())
               ? &ctx.coastal_ai->segmenter
               : nullptr;
}

// 优先调用 segment_coastal_scene（接入 coastal_seg.onnx，未就绪时平滑降级纯 C++ segment_open_ocean），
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
    bool on_tidal_flat = false;
    bool is_sky_only = false;

    ImageView mask_view() const noexcept {
        return effective_mask.empty() ? raw.mask_small.view() : effective_mask.view();
    }

    // 要求存在真实深海或连通翠绿赶海浅滩锚点，避免把有效青绿浅滩岸格误判为无海并拉黑。
    bool arrived_at_coast() const noexcept {
        if (is_sky_only) return false;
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

SurfAwareOceanCheck evaluate_ocean_with_surf(const ImageView& frame_bgr,
                                             const CoastalSegmenterAI* seg_ai = nullptr,
                                             const CoordMapper* mapper = nullptr) {
    SurfAwareOceanCheck out{};
    const CoastalSceneSegment scene = segment_coastal_scene(frame_bgr, seg_ai, mapper);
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
    return out;
}

// 朝当前镜头正前方守卫直走最多 max_s 秒，实时检测见海早停（含白浪扩展防空气墙）与卡墙。
bool guarded_walk_to_ocean(TaskContext& ctx,
                           VirtualJoystick& joy,
                           NavSession* nav,
                           double max_s,
                           bool& out_stalled,
                           Image& io_last_frame) {
    out_stalled = false;
    struct JoyMoveGuard {
        VirtualJoystick& joy_ref;
        ~JoyMoveGuard() noexcept { joy_ref.release_move(); }
    } move_guard{joy};

    if (ctx.should_stop()) {
        return false;
    }
    VisualOdometry2D local_vo;
    StallDetector local_stall(4, 1.2, 0.15);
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

        // 对话弹窗/奶油气泡在场时镜头会被抬起露夜空，严禁误判到位，立刻标卡滞交由外层自愈。
        if (ctx.mapper != nullptr) {
            const ImageView cv = cap.value.view();
            const bool dlg_hit = (ctx.dialogue != nullptr && ctx.dialogue->detect(cv, *ctx.mapper).has_value());
            bool cream_hit = DialogueDetector::has_cream_bubble_body(cv, *ctx.mapper);
            if (cream_hit && !dlg_hit) {
                const bool on_hud = (ctx.hud_probe != nullptr && ctx.hud_probe->is_idle_hud(cv, *ctx.mapper)) ||
                                    petit::detail::is_main_world_hud(ctx, cv);
                if (on_hud) {
                    cream_hit = false;
                }
            }
            if (cream_hit || dlg_hit) {
                out_stalled = true;
                io_last_frame = std::move(cap.value);
                return false;
            }
        }

        const auto ocheck = evaluate_ocean_with_surf(
            cap.value.view(), active_coastal_segmenter(ctx), ctx.mapper);
        io_last_frame = std::move(cap.value);
        if (ocheck.arrived_at_coast()) {
            return true;
        }
    }
    return false;
}

} // namespace

NavTaskProfile nav_profile_from_tag(std::string_view task_tag) noexcept {
    if (ieq_ascii(task_tag, "woodcutting") || ieq_ascii(task_tag, "auto_woodcutting")) {
        return NavTaskProfile::Woodcutting;
    }
    if (ieq_ascii(task_tag, "coastal_fishing")) return NavTaskProfile::CoastalFishing;
    if (ieq_ascii(task_tag, "river_fishing")) return NavTaskProfile::RiverFishing;
    if (ieq_ascii(task_tag, "bazaar_fishing") || ieq_ascii(task_tag, "bazaar_bridge_fishing")) {
        return NavTaskProfile::BazaarFishing;
    }
    if (ieq_ascii(task_tag, "coastal_pickup")) return NavTaskProfile::CoastalPickup;
    if (ieq_ascii(task_tag, "bug_catch") || ieq_ascii(task_tag, "auto_bug_catch")) {
        return NavTaskProfile::BugCatch;
    }
    if (ieq_ascii(task_tag, "tongs") || ieq_ascii(task_tag, "tongs_catch") || ieq_ascii(task_tag, "auto_tongs")) {
        return NavTaskProfile::TongsCatch;
    }
    if (ieq_ascii(task_tag, "npc_chat")) return NavTaskProfile::NpcChat;
    if (ieq_ascii(task_tag, "navigate_to_coast") || ieq_ascii(task_tag, "coast")) {
        return NavTaskProfile::NavigateToCoast;
    }
    return NavTaskProfile::AutoNavigate;
}

std::optional<TileCoord> NavSession::find_nearest_shore_tile_filtered(
    float tx,
    float ty,
    std::string_view task_tag,
    const std::set<std::pair<int, int>>* excluded_shores) const {
    if (!active_ || grid_.empty() || !std::isfinite(tx) || !std::isfinite(ty)) return std::nullopt;
    const int w = grid_.width();
    const int h = grid_.height();
    bool has_outer = false;
    const std::vector<std::uint8_t> outer = compute_outer_ocean_mask(grid_, &has_outer);

    auto is_excluded = [&](int gx, int gy) noexcept {
        return excluded_shores != nullptr && excluded_shores->count({gx, gy}) > 0;
    };

    auto check_shore_adj = [&](int gx, int gy, bool require_outer) -> std::pair<bool, bool> {
        if (require_outer) {
            return check_adj_outer_ocean(grid_, outer, gx, gy);
        }
        bool adj8 = false;
        for (int d = 0; d < 8; ++d) {
            const int nx = gx + kDx8[d];
            const int ny = gy + kDy8[d];
            if (grid_.in_bounds(nx, ny) && grid_.cell_kind(nx, ny) == GridCellKind::WaterDeep) {
                adj8 = true;
                if (d < 4) return {true, true};
            }
        }
        return {adj8, false};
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

        auto pick_dijkstra = [&](bool require_outer, bool avoid_cliff, bool prefer_open_beach) -> std::optional<TileCoord> {
            std::optional<TileCoord> best;
            double best_cost = std::numeric_limits<double>::infinity();
            double best_d2 = std::numeric_limits<double>::infinity();
            bool best_pref = false;
            for (int gy = 0; gy < h; ++gy) {
                for (int gx = 0; gx < w; ++gx) {
                    const double c = dist[idx_of(gx, gy)];
                    if (!std::isfinite(c)) continue;
                    if (grid_.cell_kind(gx, gy) != GridCellKind::Walkable) continue;
                    if (is_excluded(gx, gy)) continue;
                    if (!is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, task_tag)) {
                        continue;
                    }
                    if (avoid_cliff && has_neighbor_kind8(grid_, gx, gy, GridCellKind::CliffHigh)) continue;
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

        if (has_outer) {
            if (auto open_safe = pick_dijkstra(true, true, true); open_safe.has_value()) return open_safe;
            if (auto safe = pick_dijkstra(true, true, false); safe.has_value()) return safe;
            if (auto any_outer = pick_dijkstra(true, false, false); any_outer.has_value()) return any_outer;
        }
        if (auto safe_any = pick_dijkstra(false, true, false); safe_any.has_value()) return safe_any;
        if (auto any_w = pick_dijkstra(false, false, false); any_w.has_value()) return any_w;
    }

    // 2. 兜底回退（兼容隔离合成图单测）：当 Dijkstra 无可达岸格时，按欧氏距离选最近未排除岸格。
    auto search_euclid = [&](bool require_outer, bool avoid_cliff, bool honor_excl) -> std::optional<TileCoord> {
        std::optional<TileCoord> best;
        double best_d2 = std::numeric_limits<double>::infinity();
        bool best_pref = false;
        for (int gy = 0; gy < h; ++gy) {
            for (int gx = 0; gx < w; ++gx) {
                if (grid_.cell_kind(gx, gy) != GridCellKind::Walkable) continue;
                if (honor_excl && is_excluded(gx, gy)) continue;
                if (!is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, task_tag)) {
                    continue;
                }
                if (avoid_cliff && has_neighbor_kind8(grid_, gx, gy, GridCellKind::CliffHigh)) continue;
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

    for (bool honor_excl : {true, false}) {
        if (!honor_excl && excluded_shores == nullptr) break;
        if (has_outer) {
            if (auto safe = search_euclid(true, true, honor_excl); safe.has_value()) return safe;
            if (auto any_outer = search_euclid(true, false, honor_excl); any_outer.has_value()) return any_outer;
        }
        if (auto safe_any = search_euclid(false, true, honor_excl); safe_any.has_value()) return safe_any;
        if (auto any_w = search_euclid(false, false, honor_excl); any_w.has_value()) return any_w;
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

    // 1. 海岸画像（海钓 / 赶海 / 赶海钳 / 返海）：优先沿与外海连通的平地海岸环带布点，避开内陆塘与陡崖。
    if (prof == NavTaskProfile::CoastalFishing || prof == NavTaskProfile::CoastalPickup ||
        prof == NavTaskProfile::TongsCatch || prof == NavTaskProfile::NavigateToCoast) {
        bool has_outer = false;
        const std::vector<std::uint8_t> outer = compute_outer_ocean_mask(grid_, &has_outer);
        if (has_outer) {
            std::vector<TileCoord> shore_tiles;
            std::vector<TileCoord> shore_with_cliff;
            for (int gy = 0; gy < grid_.height(); ++gy) {
                for (int gx = 0; gx < grid_.width(); ++gx) {
                    if (!is_safe_flat(gx, gy)) continue;
                    const auto [adj8, adj4] = check_adj_outer_ocean(grid_, outer, gx, gy);
                    (void)adj4;
                    if (!adj8) continue;
                    if (has_neighbor_kind8(grid_, gx, gy, GridCellKind::CliffHigh)) {
                        shore_with_cliff.push_back({gx, gy});
                    } else {
                        shore_tiles.push_back({gx, gy});
                    }
                }
            }
            auto& ring = shore_tiles.empty() ? shore_with_cliff : shore_tiles;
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
                if (has_neighbor_kind8(grid_, gx, gy, GridCellKind::CliffHigh)) continue;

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

CoastNavResult NavSession::navigate_to_coast(TaskContext& ctx,
                                             VirtualJoystick& joy,
                                             double timeout_s,
                                             bool allow_uncached_map_fallback) {
    CoastNavResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "navigate_to_coast 缺少核心上下文";
        return res;
    }

    const double t0 = ctx.clock->now_s();
    const double deadline = t0 + std::clamp(timeout_s, 3.0, 300.0);
    Image last_frame;

    struct NavJoyReleaseGuard {
        VirtualJoystick& joy_ref;
        ~NavJoyReleaseGuard() noexcept { joy_ref.release_all(); }
    } joy_release_guard{joy};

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
        const auto ocheck = evaluate_ocean_with_surf(
            last_frame.view(), active_coastal_segmenter(ctx), ctx.mapper);
        if (ocheck.arrived_at_coast()) {
            return finish(true, true, "当前画面已在海边");
        }
        if (ocheck.horizon_ratio >= kHorizonOceanRatioThresh) {
            ensure_pitch_locked();
            if (ctx.should_stop()) return finish(false, false, "任务已停止");
            // 压满俯视后重抓帧复检：若是仰角蓝天/夜空，俯视后 horizon_ratio 与下屏海面均归零，跳过 Tier 1 直进 Tier 2。
            bool horizon_confirmed = true;
            if (auto pcap = ctx.frames->capture(); pcap.ok() && !pcap.value.empty()) {
                last_frame = std::move(pcap.value);
                const auto post_oc = evaluate_ocean_with_surf(
                    last_frame.view(), active_coastal_segmenter(ctx), ctx.mapper);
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
        if (ctx.should_stop()) return finish(false, false, "任务已停止");
        res.used_cached_map = true;
        int stall_streak = 0;
        int blind_reached_retries = 0;
        std::set<std::pair<int, int>> failed_shores;
        // 为 Tier 3 实时 M 图 360° 外海方位兜底严格保留 35% (<=28s) 预算（timeout>=10s 时始终生效），防止缓存假岸耗尽超时。
        const double tier3_reserve_s =
            (allow_uncached_map_fallback && timeout_s >= 10.0) ? std::min(28.0, timeout_s * 0.35) : 0.0;
        const double tier2_deadline = deadline - tier3_reserve_s;
        ::petit::MoveReleaseGuard tier2_move_guard(&joy);
        while (!ctx.should_stop() && ctx.clock->now_s() < tier2_deadline) {
            (void)poll_overrides();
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
                if (failed_shores.size() < 200u) {
                    continue;
                }
                joy.release_move();
                publish_state("unreachable", *goal, {}, true, {}, "unreachable");
                break;
            }

            Image cur_frame;
            const double rem_tier2_s = std::max(0.0, tier2_deadline - ctx.clock->now_s());
            if (rem_tier2_s < 1.2) break;
            const int step_budget = std::clamp(static_cast<int>((rem_tier2_s - 0.5) / 1.2), 1, 6);
            const bool reached = step_along_path(
                ctx, joy, last_frame, cur_frame, path, /*max_steps=*/step_budget, "to_coast", /*keep_holding=*/true,
                tier2_deadline);
            if (!cur_frame.empty()) {
                last_frame = std::move(cur_frame);
                const auto ocheck = evaluate_ocean_with_surf(
                    last_frame.view(), active_coastal_segmenter(ctx), ctx.mapper);
                if (ocheck.arrived_at_coast()) {
                    return finish(true, true, "经由缓存岛图 A* 导航已见海到位");
                }
                if (ocheck.horizon_ratio >= kHorizonOceanRatioThresh &&
                    std::hypot(goal->center_x() - pose_.pose().x, goal->center_y() - pose_.pose().y) <= 3.0) {
                    joy.release_move();
                    bool st_h = false;
                    if (guarded_walk_to_ocean(ctx, joy, this,
                                              std::min(2.2, std::max(0.25, deadline - ctx.clock->now_s())),
                                              st_h, last_frame)) {
                        return finish(true, true, "经由缓存岛图接近并直走入海边视野");
                    }
                }
            }
            if (ctx.should_stop()) return finish(false, false, "任务已停止");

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
                                        last_frame.view(), active_coastal_segmenter(ctx), ctx.mapper);
                // 刚抵沙滩干沙边或崖边草地时海面可能尚未进入俯视视野（或仅露在画面上缘），
                // 先朝外海方向带自动跳跃直走最多 3.5s 贴近浪线再复测，绝不未迈最后两步就拉黑真岸格重开大地图。
                if (!ocheck.arrived_at_coast() && !ctx.should_stop()) {
                    bool st_near = false;
                    (void)guarded_walk_to_ocean(
                        ctx, joy, this, std::min(3.5, std::max(0.35, deadline - ctx.clock->now_s())),
                        st_near, last_frame);
                    if (!last_frame.empty()) {
                        ocheck = evaluate_ocean_with_surf(
                            last_frame.view(), active_coastal_segmenter(ctx), ctx.mapper);
                    }
                }
                if (ocheck.effective_ratio >= 0.045 ||
                    (!ocheck.is_sky_only &&
                     (ocheck.raw_deep_ratio >= 0.030 || ocheck.tidal_ratio >= 0.08 ||
                      (ocheck.horizon_ratio >= 0.06 && ocheck.raw_deep_ratio >= 0.02)))) {
                    return finish(true, true, "已通过缓存岛图抵达并实拍确认海边");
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
                const bool did_reprobe =
                    (ctx.clock->now_s() + 2.5 < tier2_deadline) ? maybe_reprobe(ctx, true, false) : false;
                if (!did_reprobe && !ctx.should_stop()) {
                    // 仅在开启自动跳跃时检查脚前黄色跳跃圆钮并并发按跳翻越，否则直接走侧移绕障。
                    const bool jump_ready =
                        options_.auto_jump_on_prompt &&
                        !last_frame.empty() && ctx.mapper != nullptr &&
                        ::petit::JumpPromptDetector::is_visible(last_frame.view(), *ctx.mapper);
                    if (jump_ready) {
                        (void)joy.push(-VirtualJoystick::kPi * 0.5, 1.0);
                        (void)joy.tap_slot("jump_button", 0.05, /*resume_move=*/true);
                        if (!ctx.should_stop()) {
                            (void)joy.step_move(-VirtualJoystick::kPi * 0.5, 1.0, 0.35, true);
                        }
                    } else {
                        // 纠偏处于限频冷却期（如刚做完开局前探或顶到广场木桌）：先退步再明显侧移绕开障碍，
                        // 并清零残留 stall_ 防止下轮绕行路径被残留卡滞标志直接踢出 Tier 2。
                        (void)joy.step_move(VirtualJoystick::kPi * 0.5, 0.90, 0.42, true);
                        if (!ctx.should_stop()) {
                            const double side_ang = ((stall_streak % 2) == 1) ? 0.0 : VirtualJoystick::kPi;
                            (void)joy.step_move(side_ang, 1.0, 0.58, true);
                        }
                    }
                }
                stall_.reset();
                if (stall_streak >= 5) {
                    if (options_.unstuck.enable_visit_unstuck &&
                        ctx.clock->now_s() + 6.0 < tier2_deadline && !ctx.should_stop()) {
                        const auto ur = ::petit::try_unstuck_recovery(
                            ctx, &joy, this, options_.unstuck, unstuck_state_);
                        if (ur.recovered && !ctx.should_stop()) {
                            stall_.reset();
                            stall_streak = 0;
                            failed_shores.clear();
                            (void)::petit::lock_top_down_pitch(ctx, joy);
                            continue;
                        }
                    }
                    break;
                }
            } else {
                stall_streak = 0;
                // 仅当确实到期需开图时再松杆，避免常规循环无谓中断连续推杆；
                // 返海寻路期间将周期性非卡滞开图间隔下限提高到 25s，避免每走几秒就开一次大地图。
                const double now_s = ctx.clock->now_s();
                const double coast_reprobe_gap_s = std::max(25.0, options_.min_reprobe_interval_s);
                const bool reprobe_due =
                    (now_s + 3.0 < tier2_deadline) &&
                    ((now_s - last_reprobe_s_) + 1e-9 >= coast_reprobe_gap_s) &&
                    reprobe_policy_.should_reprobe({pose_.pose().sigma_xy, events_since_reprobe_,
                                                    consecutive_jump_fails_, false, false});
                if (reprobe_due) {
                    joy.release_move();
                    (void)maybe_reprobe(ctx, false, false);
                }
            }
        }
        joy.release_move();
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
                LocalMapCloseGuard close_guard(ctx);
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
            first_frame.view(), active_coastal_segmenter(ctx), ctx.mapper);
        if (ocheck.arrived_at_coast()) {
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
