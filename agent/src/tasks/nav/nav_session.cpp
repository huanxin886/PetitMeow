#include "petit/nav/nav_session.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <limits>
#include <set>
#include <utility>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/grid_diff_localizer.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/png_loader.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "../task_internal.hpp"

namespace petit::nav {

namespace {

namespace fs = std::filesystem;

constexpr double kArrivalRadiusTiles = 0.85;
constexpr double kJumpArrivalRadiusTiles = 0.50;
constexpr double kWaypointAdvanceRadiusTiles = 0.45;
constexpr double kWaypointClearAdvanceRadiusTiles = 1.25;
constexpr double kUnanchoredSigmaXy = 2.5;
constexpr double kUnanchoredSigmaYawDeg = 25.0;
constexpr double kFallbackDegPerCamPx = 0.215;

double dist_point_to_segment(double px, double py, double ax, double ay, double bx, double by) noexcept {
    const double dx = bx - ax;
    const double dy = by - ay;
    const double len2 = dx * dx + dy * dy;
    if (len2 <= 1e-9) {
        return std::hypot(px - ax, py - ay);
    }
    const double t = std::clamp(((px - ax) * dx + (py - ay) * dy) / len2, 0.0, 1.0);
    return std::hypot(px - (ax + t * dx), py - (ay + t * dy));
}

// 检测画面中央 3D 场景是否具备真实纹理（排除离线单测纯色合成帧），用于原地转镜的视觉吞帧闭环校验。
bool frame_has_scene_texture(const ImageView& img) noexcept {
    if (img.empty() || img.channels() < 3 || img.width() < 32 || img.height() < 32) return false;
    const int w = img.width();
    const int h = img.height();
    const int ch = img.channels();
    const int x0 = (w * 22) / 100;
    const int x1 = (w * 78) / 100;
    const int y0 = (h * 22) / 100;
    const int y1 = (h * 78) / 100;
    const int step = std::max(4, std::min(w, h) / 60);
    std::array<int, 256> hist{};
    int cnt = 0;
    for (int y = y0; y < y1; y += step) {
        const std::uint8_t* row = img.row(y);
        for (int x = x0; x < x1; x += step) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int lum = (114 * p[0] + 587 * p[1] + 299 * p[2]) / 1000;
            ++hist[static_cast<std::size_t>(std::clamp(lum, 0, 255))];
            ++cnt;
        }
    }
    if (cnt < 20) return false;
    const int t10 = cnt / 10;
    const int t90 = (cnt * 9) / 10;
    int acc = 0, p10 = 0, p90 = 0;
    bool got10 = false;
    for (int v = 0; v < 256; ++v) {
        acc += hist[static_cast<std::size_t>(v)];
        if (!got10 && acc > t10) {
            p10 = v;
            got10 = true;
        }
        if (acc > t90) {
            p90 = v;
            break;
        }
    }
    return (p90 - p10) >= 18;
}

// 计算两帧中央 3D 视口（避开四周 HUD 与中心角色体）的采样像素差中位数与 75 分位数，用于判断转镜拖拽是否真生效。
bool compute_center_scene_diff(const ImageView& a, const ImageView& b, int& out_p50, int& out_p75) noexcept {
    out_p50 = 0;
    out_p75 = 0;
    if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
        a.channels() < 3 || b.channels() < 3) {
        return false;
    }
    const int w = a.width();
    const int h = a.height();
    const int ca = a.channels();
    const int cb = b.channels();
    const int x0 = (w * 22) / 100;
    const int x1 = (w * 78) / 100;
    const int y0 = (h * 20) / 100;
    const int y1 = (h * 78) / 100;
    const int cx0 = (w * 42) / 100;
    const int cx1 = (w * 58) / 100;
    const int cy0 = (h * 36) / 100;
    const int cy1 = (h * 72) / 100;
    const int step = std::max(4, std::min(w, h) / 70);
    std::array<int, 256> hist{};
    int cnt = 0;
    for (int y = y0; y < y1; y += step) {
        const std::uint8_t* ra = a.row(y);
        const std::uint8_t* rb = b.row(y);
        const bool in_cy = (y >= cy0 && y < cy1);
        for (int x = x0; x < x1; x += step) {
            if (in_cy && x >= cx0 && x < cx1) continue;
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(ca);
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(cb);
            const int d = (std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])) +
                           std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])) +
                           std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2]))) /
                          3;
            ++hist[static_cast<std::size_t>(std::clamp(d, 0, 255))];
            ++cnt;
        }
    }
    if (cnt < 20) return false;
    const int t50 = cnt / 2;
    const int t75 = (cnt * 3) / 4;
    int acc = 0;
    bool got50 = false;
    for (int v = 0; v < 256; ++v) {
        acc += hist[static_cast<std::size_t>(v)];
        if (!got50 && acc > t50) {
            out_p50 = v;
            got50 = true;
        }
        if (acc > t75) {
            out_p75 = v;
            break;
        }
    }
    return true;
}

std::uint64_t compute_center_scene_hash(const ImageView& img) noexcept {
    if (img.empty() || img.channels() < 3 || img.width() < 32 || img.height() < 32) return 0u;
    const int w = img.width();
    const int h = img.height();
    const int ch = img.channels();
    const int x0 = (w * 22) / 100;
    const int x1 = (w * 78) / 100;
    const int y0 = (h * 20) / 100;
    const int y1 = (h * 78) / 100;
    const int step = std::max(4, std::min(w, h) / 48);
    std::uint64_t hval = 14695981039346656037ull;
    for (int y = y0; y < y1; y += step) {
        const std::uint8_t* row = img.row(y);
        for (int x = x0; x < x1; x += step) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            hval ^= static_cast<std::uint64_t>(p[0]);
            hval *= 1099511628211ull;
            hval ^= static_cast<std::uint64_t>(p[1]);
            hval *= 1099511628211ull;
            hval ^= static_cast<std::uint64_t>(p[2]);
            hval *= 1099511628211ull;
        }
    }
    return (hval == 0u) ? 1u : hval;
}

std::string format_opaque_island_key(std::string_view island_id) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::uint64_t h = hash_target_key_fnv1a(island_id);
    std::string out = "isle_0000000000000000";
    for (int i = 15; i >= 0; --i) {
        out[static_cast<std::size_t>(5 + i)] = kHex[h & 0xFu];
        h >>= 4;
    }
    return out;
}

double monotonic_now_s() noexcept {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

template <typename AcceptFn>
std::optional<TileCoord> scan_nearest_tile(const WeightedTraversableGrid& grid,
                                           double qx,
                                           double qy,
                                           AcceptFn&& accept_fn) {
    std::optional<TileCoord> best;
    double best_d2 = std::numeric_limits<double>::infinity();
    bool best_pref = false;
    for (int gy = 0; gy < grid.height(); ++gy) {
        for (int gx = 0; gx < grid.width(); ++gx) {
            bool pref = false;
            if (!accept_fn(gx, gy, pref)) continue;
            const double dx = static_cast<double>(gx) + 0.5 - qx;
            const double dy = static_cast<double>(gy) + 0.5 - qy;
            const double d2 = dx * dx + dy * dy;
            if (d2 + 1e-9 < best_d2 || (std::abs(d2 - best_d2) <= 1e-9 && pref && !best_pref)) {
                best_d2 = d2;
                best_pref = pref;
                best = TileCoord{gx, gy};
            }
        }
    }
    return best;
}

// 通用 3D 斜视大地图高程反投影（Z-buffer 由高到低求交）：
// 游戏大地图为全岛统一固定俯角的北向 3D 镜头，海拔高于海平面的角色箭标会按统一比例
// Δy = -κ * max(0, elev - 1) 偏北投影（κ=0.85 格/层，经 0..4 层实测验证）；
// 给定缓存高程栅格 elevation.bin，沿视角射线由高到低找首个自洽可通行高程层即可还原真实站位，
// 不含任何孤立块格数阈值、颜色阈值或单图假设，且保持连续亚像素精度供航向反推。
bool unproject_map_height_parallax(const WeightedTraversableGrid& grid,
                                   Vec2d& io_tile,
                                   std::string* out_log = nullptr) {
    if (grid.empty() || !grid.has_elevation()) return false;
    if (io_tile.x < 0.0 || io_tile.y < 0.0 ||
        io_tile.x >= static_cast<double>(grid.width()) ||
        io_tile.y >= static_cast<double>(grid.height())) {
        return false;
    }
    constexpr double kParallaxTilesPerTier = 0.85;
    const int gx = std::clamp(static_cast<int>(std::floor(io_tile.x)), 0, grid.width() - 1);
    const int gy0 = std::clamp(static_cast<int>(std::floor(io_tile.y)), 0, grid.height() - 1);
    const int e0 = grid.is_walkable(gx, gy0) ? static_cast<int>(grid.elevation_at(gx, gy0)) : 0;
    for (int e = 4; e >= 2; --e) {
        if (e < e0) continue;
        const double yc = io_tile.y + kParallaxTilesPerTier * static_cast<double>(e - 1);
        static constexpr double kOffs[3] = {0.0, 0.45, -0.45};
        for (double off : kOffs) {
            const int gy = static_cast<int>(std::floor(yc + off));
            if (gy < 0 || gy >= grid.height()) continue;
            if (!grid.is_walkable(gx, gy)) continue;
            if (static_cast<int>(grid.elevation_at(gx, gy)) != e) continue;
            const double new_y = (off == 0.0) ? yc : (static_cast<double>(gy) + 0.5);
            if (out_log != nullptr) {
                *out_log = "[NAV_UNPROJ] obs=(" + std::to_string(io_tile.x) + "," +
                           std::to_string(io_tile.y) + ",e0=" + std::to_string(e0) +
                           ") -> (" + std::to_string(io_tile.x) + "," + std::to_string(new_y) +
                           ",e=" + std::to_string(e) + ")";
            }
            io_tile.y = new_y;
            return true;
        }
    }
    return false;
}

bool detect_preferred_max_zoom(const fs::path& pi_root, std::string_view preferred_id) {
    auto read_flag = [&](std::string_view id, std::int64_t& out_updated_at) -> std::optional<bool> {
        if (id.empty() || !is_safe_island_id(id)) return std::nullopt;
        const auto d = island_dir_path(pi_root, id);
        std::error_code ec;
        if (!d.ok() || !fs::exists(d.value / "pano_meta.json", ec) || !fs::exists(d.value / "grid.bin", ec)) {
            return std::nullopt;
        }
        auto mr = load_island_meta(d.value / "pano_meta.json");
        if (!mr.ok()) return std::nullopt;
        out_updated_at = mr.value.updated_at;
        return mr.value.flat_max_zoom;
    };
    std::int64_t ts = 0;
    if (auto f = read_flag(preferred_id, ts); f.has_value()) {
        return *f;
    }
    bool best_flag = false;
    std::int64_t best_ts = -1;
    for (const auto& id : list_cached_island_ids(pi_root)) {
        std::int64_t cur_ts = 0;
        if (auto f = read_flag(id, cur_ts); f.has_value()) {
            if (best_ts < 0 || cur_ts >= best_ts) {
                best_ts = cur_ts;
                best_flag = *f;
            }
        }
    }
    return best_flag;
}

std::optional<Image> open_zoom_capture_map(TaskContext& ctx,
                                           const NavSessionOptions& opt,
                                           bool use_max_zoom,
                                           int& io_map_open_count,
                                           bool& out_opened,
                                           std::string* out_profile_name = nullptr,
                                           bool keep_open = false) {
    out_opened = false;
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return std::nullopt;
    if (!open_mobile_map(ctx, 1.35, out_profile_name)) return std::nullopt;
    MapOverlayGuard close_guard(ctx, !keep_open);
    ++io_map_open_count;
    out_opened = true;
    // PR #54：最大放大平面图同样必须先在默认宽视野开图定位/识别岛屿，绝不先盲点 8 次 '+' 把角色踢出视野；
    // 仅旧版全景图（use_max_zoom=false）保留最小倍率缩回。
    if (!use_max_zoom) {
        if (!ensure_min_map_zoom(ctx, opt.assume_min_zoom, opt.manual_zoom_grace_s) || ctx.should_stop()) {
            close_guard.close_now();
            return std::nullopt;
        }
    } else if (ctx.should_stop()) {
        close_guard.close_now();
        return std::nullopt;
    }
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) {
        close_guard.close_now();
        return std::nullopt;
    }
    return std::move(cap.value);
}

std::string derive_phase_from_status(std::string_view status) {
    if (status == "idle") return "idle";
    if (status == "ready") return "ready";
    if (status == "unreachable" || status == "all_unreachable") return "unreachable";
    return "running";
}

} // namespace

void NavSession::reset_state() { *this = NavSession{}; }

bool is_valid_map_checkpoint_density(std::string_view raw) noexcept {
    return common::ieq_ascii(raw, "low") || common::ieq_ascii(raw, "medium") ||
           common::ieq_ascii(raw, "high");
}

MapCheckpointDensity parse_map_checkpoint_density(std::string_view raw,
                                                  MapCheckpointDensity fallback) noexcept {
    if (common::ieq_ascii(raw, "low")) return MapCheckpointDensity::Low;
    if (common::ieq_ascii(raw, "medium")) return MapCheckpointDensity::Medium;
    if (common::ieq_ascii(raw, "high")) return MapCheckpointDensity::High;
    return fallback;
}

std::string_view map_checkpoint_density_wire_name(MapCheckpointDensity d) noexcept {
    switch (d) {
    case MapCheckpointDensity::Low: return "low";
    case MapCheckpointDensity::Medium: return "medium";
    case MapCheckpointDensity::High: return "high";
    }
    return "medium";
}

void apply_checkpoint_density(MapCheckpointDensity density, NavSessionOptions& opt) noexcept {
    opt.checkpoint_density = density;
    switch (density) {
    case MapCheckpointDensity::Low:
        // 低密度：锁镜头单次标定后默认零周期开图（仅真卡滞/跳失败触发），数值阈值同步保持严格单调。
        opt.sigma_reprobe_thresh = 16.0f;
        opt.reprobe_every_n_events = 30;
        opt.min_reprobe_interval_s = 120.0;
        opt.long_leg_reprobe_tiles = 240.0;
        opt.zero_periodic_reprobe = true;
        break;
    case MapCheckpointDensity::Medium:
        // 中密度（默认）：锁镜头低漂移下兼顾精度与效率，长途 ~80 格（~48m）或 32s 复核一次。
        opt.sigma_reprobe_thresh = 6.0f;
        opt.reprobe_every_n_events = 10;
        opt.min_reprobe_interval_s = 32.0;
        opt.long_leg_reprobe_tiles = 80.0;
        opt.zero_periodic_reprobe = false;
        break;
    case MapCheckpointDensity::High:
        // 高密度：复杂多高台/密集障碍环境频繁开图复核，约 20 格或 10s 校准一次。
        opt.sigma_reprobe_thresh = 2.5f;
        opt.reprobe_every_n_events = 4;
        opt.min_reprobe_interval_s = 10.0;
        opt.long_leg_reprobe_tiles = 20.0;
        opt.zero_periodic_reprobe = false;
        break;
    }
}

namespace {

// 校准虚拟摇杆圆心：在 BPP/平面缓存图下直接使用实机 cmd 150 标定的精确物理圆心偏移 (-1.3, -3.0) * scale
// （720p 下 266,523 -> 265,520，全 360° 12 向实测残差 0.0014°），绝不用启发式白环检测避免亮雪地误偏 ±12px 引入 6° 偏航！
void ensure_joystick_center_calibrated(TaskContext& ctx,
                                       VirtualJoystick& joy,
                                       const Image& frame,
                                       const IslandMeta& meta) noexcept {
    if (joy.calibrated_center().has_value()) {
        return;
    }
    if ((meta.flat_max_zoom || meta.bpp_used) && ctx.mapper != nullptr) {
        const Point nom = ctx.mapper->point("joystick_center");
        const double s = std::max(0.25, ctx.mapper->scale());
        joy.set_calibrated_center(Point{
            static_cast<int>(std::lround(static_cast<double>(nom.x) - 1.3 * s)),
            static_cast<int>(std::lround(static_cast<double>(nom.y) - 3.0 * s)),
        });
        return;
    }
    if (!joy.is_moving() && !frame.empty()) {
        (void)joy.calibrate_from_frame(frame.view());
    }
}

} // namespace

void NavSession::reset_reprobe_calib_window(double anchor_x,
                                            double anchor_y,
                                            double anchor_yaw_deg,
                                            bool anchor_yaw_known,
                                            bool has_anchor) noexcept {
    reprobe_has_anchor_ = has_anchor;
    reprobe_anchor_x_ = anchor_x;
    reprobe_anchor_y_ = anchor_y;
    reprobe_anchor_yaw_ = normalize_angle_deg(anchor_yaw_deg);
    reprobe_anchor_yaw_known_ = anchor_yaw_known;
    reprobe_walk_s_ = 0.0;
    reprobe_slow_walk_s_ = 0.0;
    reprobe_sprint_s_ = 0.0;
    reprobe_pred_dist_tiles_ = 0.0;
    reprobe_pred_dx_tiles_ = 0.0;
    reprobe_pred_dy_tiles_ = 0.0;
    reprobe_cam_drag_dx_ = 0.0;
    reprobe_cam_drag_abs_dx_ = 0.0;
    wall_slide_streak_ = 0;
    prev_step_holding_ = false;
    prev_move_rel_deg_ = 0.0;
    reprobe_had_stall_ = false;
    last_hold_motion_clock_s_ = -1.0;
}

bool NavSession::try_attach(TaskContext& ctx, std::string_view task_tag, const NavSessionOptions& opt) {
    reset_state();
    options_.auto_jump_on_prompt = opt.auto_jump_on_prompt;
    if (!opt.use_cached_map) return false;
    const fs::path pi_root = resolve_pi_root(ctx, opt.pi_root);
    if (list_cached_island_ids(pi_root).empty()) return false;

    std::string selected_id;
    std::optional<PlayerArrowHit> init_arrow;
    Image init_map_frame;
    bool opened_initial_map = false;
    bool loaded_calib_file = false;
    const bool use_max_zoom = detect_preferred_max_zoom(pi_root, opt.island_id);
    CalibrationData calib{};
    std::string confirmed_profile_name;
    // 若最大放大平面图在岛屿未知时先开图匹配岛屿，保持浮层打开直供 reprobe_player_on_map 零重开复用，节省 ~5-6s。
    std::optional<MapOverlayGuard> attach_map_guard;

    if (!opt.island_id.empty()) {
        if (!is_safe_island_id(opt.island_id)) return false;
        const auto dir_res = island_dir_path(pi_root, opt.island_id);
        std::error_code ec;
        if (!dir_res.ok() || !fs::exists(dir_res.value / "pano_meta.json", ec) ||
            !fs::exists(dir_res.value / "grid.bin", ec)) {
            return false;
        }
        selected_id = opt.island_id;
        if (auto cr = load_calibration(dir_res.value / "calibration.json"); cr.ok()) {
            calib = std::move(cr.value);
            loaded_calib_file = true;
        }
        // 最大放大平面图在已知岛屿 ID 时跳过冗余的宽图预开，交由后续 reprobe_player_on_map 一次完成宽视野定位->放大配准。
        if (opt.allow_initial_map_open && !use_max_zoom) {
            if (auto frame = open_zoom_capture_map(ctx, opt, use_max_zoom, map_open_count_, opened_initial_map,
                                                   &confirmed_profile_name);
                frame.has_value()) {
                const std::string eff_name =
                    !confirmed_profile_name.empty() ? confirmed_profile_name : calib.self_player_name;
                const auto loc = locate_player_adaptive(frame->view(), make_name_ocr_cb(ctx), make_full_ocr_cb(ctx),
                                                        eff_name, {}, calib.arrow_foot_offset_px);
                if (loc.found && loc.player.tier == PlayerLocateTier::Arrow &&
                    (loc.player.yaw_known || loc.player.confidence >= 0.65)) {
                    init_arrow = loc.player;
                }
                init_map_frame = std::move(*frame);
            }
            if (ctx.should_stop()) return false;
        }
    } else {
        if (!opt.allow_initial_map_open) return false;
        auto map_frame = open_zoom_capture_map(ctx, opt, use_max_zoom, map_open_count_, opened_initial_map,
                                               &confirmed_profile_name, /*keep_open=*/use_max_zoom);
        if (!map_frame.has_value()) return false;
        if (use_max_zoom) attach_map_guard.emplace(ctx, true);
        const std::string planet_name = ocr_planet_name(ctx, map_frame->view(), "island");
        const std::string fp_id = make_island_id(planet_name, dhash64_to_hex(compute_dhash64(map_frame->view())));
        const auto matched = locate_cached_island(pi_root, {}, fp_id, map_frame->view(),
                                                  opt.match_ncc_thresh, planet_name);
        if (!matched.has_value()) return false;
        selected_id = matched->first;
        attach_ncc_ = matched->second;
        if (const auto d = island_dir_path(pi_root, selected_id); d.ok()) {
            if (auto cr = load_calibration(d.value / "calibration.json"); cr.ok()) {
                calib = std::move(cr.value);
                loaded_calib_file = true;
            }
        }
        if (!confirmed_profile_name.empty()) {
            calib.self_player_name = confirmed_profile_name;
        }
        if (!use_max_zoom) {
            const std::string eff_name =
                !confirmed_profile_name.empty() ? confirmed_profile_name : calib.self_player_name;
            const auto loc = locate_player_adaptive(map_frame->view(), make_name_ocr_cb(ctx), make_full_ocr_cb(ctx),
                                                    eff_name, planet_name, calib.arrow_foot_offset_px);
            if (loc.found && loc.player.tier == PlayerLocateTier::Arrow &&
                (loc.player.yaw_known || loc.player.confidence >= 0.65)) {
                init_arrow = loc.player;
            }
        }
        init_map_frame = std::move(*map_frame);
    }
    if (init_arrow.has_value()) init_arrow->matched_name.clear();

    const auto dir_res = island_dir_path(pi_root, selected_id);
    if (!dir_res.ok()) return false;
    const fs::path island_dir = dir_res.value;
    // 若存在原子代次清单 generation.json，挂载前严格校验整代文件齐备与摘要一致；旧无清单目录自动向后兼容。
    if (auto gen_ok = verify_island_generation(island_dir); !gen_ok.ok()) {
        return false;
    }
    auto meta_res = load_island_meta(island_dir / "pano_meta.json");
    auto grid_res = load_grid_bin(island_dir / "grid.bin");
    if (!meta_res.ok() || !grid_res.ok() || grid_res.value.empty()) return false;
    if (auto elev_res = load_grid_elevation_bin(
            island_dir / "elevation.bin", grid_res.value.width, grid_res.value.height);
        elev_res.ok()) {
        grid_res.value.elevation = std::move(elev_res.value);
    }
    if (auto soft_res = load_grid_soft_cost_bin(
            island_dir / "soft_cost.bin", grid_res.value.width, grid_res.value.height);
        soft_res.ok()) {
        grid_res.value.soft_cost = std::move(soft_res.value);
    }
    TerrainZonesData loaded_zones{};
    if (auto tz_res = load_terrain_zones_bin(
            island_dir / "terrain_zones.bin", grid_res.value.width, grid_res.value.height);
        tz_res.ok()) {
        loaded_zones = std::move(tz_res.value);
    } else if (meta_res.value.bpp_used) {
        if (auto rebuilt = try_rebuild_terrain_zones_from_snapshot(
                island_dir, pi_root / "cache" / "bpp_snapshot", meta_res.value,
                grid_res.value.width, grid_res.value.height);
            rebuilt.ok()) {
            loaded_zones = std::move(rebuilt.value);
        }
    }

    // 若本地无 calibration.json 且已知画幅高度，优先使用全域在线标定或 DPI 补偿默认斜率；
    // 若已加载 calibration.json 或无 mapper（离线单测），保留原样清洗逻辑确保完全向后兼容。
    const int frame_h = ctx.mapper ? ctx.mapper->frame_height() : 0;
    if (!loaded_calib_file && frame_h > 0) {
        calib.deg_per_camera_px = ::petit::resolve_effective_deg_per_camera_px720(frame_h);
    }
    sanitize_calibration(calib);
    if (calib.yaw_calibrated) {
        ::petit::set_global_calibrated_deg_per_camera_px720(calib.deg_per_camera_px);
    }

    task_tag_ = std::string(task_tag);
    profile_ = nav_profile_from_tag(task_tag);
    island_id_ = selected_id;
    opaque_island_key_ = format_opaque_island_key(island_id_);
    island_dir_ = island_dir;
    options_ = opt;
    meta_ = std::move(meta_res.value);
    if (auto pano_res = load_png_file(island_dir / "pano_rect.png"); pano_res.ok() && !pano_res.value.empty()) {
        pano_bgr_ = std::move(pano_res.value);
    }
    base_grid_ = std::move(grid_res.value);
    terrain_zones_ = std::move(loaded_zones);
    if (auto objs_res = load_map_objects(island_dir / "objects.json"); objs_res.ok()) {
        objects_ = std::move(objs_res.value);
    }
    overrides_.island_id = selected_id;
    if (auto ov_res = load_user_overrides(island_dir / "user_overrides.json"); ov_res.ok()) {
        overrides_ = std::move(ov_res.value);
        override_rev_ = overrides_.revision;
    }
    grid_ = WeightedTraversableGrid(base_grid_);
    grid_.apply_cell_overrides(overrides_.cell_overrides);
    // 融合栅格障碍与 objects.json 房屋/果树足迹，生成 O(WH) 分类精确 EDT 软斥力与硬安全走廊。
    grid_.refresh_soft_buffer();
    grid_.apply_classified_obstacle_clearance(objects_);
    init_obstacle_overlay();
    sync_obstacle_overlay_to_grid();
    if (meta_.bpp_used && !calib.speed_calibrated && std::abs(calib.v_walk - 1.30) < 0.05) {
        // 兼容升级旧版未标定的 BPP 缓存（0.6 m/cell），防止沿用低估 3.71x 的默认步速。
        apply_bpp_metric_defaults(calib);
        sanitize_calibration(calib);
    }
    calib_ = std::move(calib);
    calib_loaded_from_file_ = loaded_calib_file;
    calib_frame_height_ = frame_h;
    reprobe_policy_ = ReprobePolicy(opt.reprobe_every_n_events, static_cast<double>(opt.sigma_reprobe_thresh), 2);
    state_writer_.emplace(island_dir_ / "minimap_state.json", kDefaultMinimapMaxHz);
    clock_ = ctx.clock;
    run_start_s_ = current_time_s(ctx.clock);
    last_reprobe_s_ = opened_initial_map ? run_start_s_ : -1e18;

    if (init_arrow.has_value() && !init_map_frame.empty()) {
        if (meta_.flat_max_zoom == use_max_zoom) {
            init_arrow = project_map_hit_to_pano_px(init_map_frame.view(), *init_arrow, pano_bgr_.view(), meta_);
        } else {
            init_arrow.reset();
        }
    }
    if (!init_arrow.has_value() && opt.allow_initial_map_open && !ctx.should_stop()) {
        bool reprobe_opened = false;
        Pose2D center_guess{};
        center_guess.x = grid_.width() * 0.5;
        center_guess.y = grid_.height() * 0.5;
        std::string rp_name;
        if (auto rp = reprobe_player_on_map(ctx, meta_, center_guess, calib_,
                                            opt.assume_min_zoom, opt.manual_zoom_grace_s,
                                            &reprobe_opened, pano_bgr_.view(), &rp_name);
            rp.has_value()) {
            rp->matched_name.clear();
            init_arrow = std::move(rp);
        }
        attach_map_guard.reset();
        if (!rp_name.empty()) confirmed_profile_name = std::move(rp_name);
        if (reprobe_opened) {
            ++map_open_count_;
            last_reprobe_s_ = current_time_s(ctx.clock);
        }
    }
    if (attach_map_guard.has_value()) {
        attach_map_guard->close_now();
        attach_map_guard.reset();
    }
    if (!confirmed_profile_name.empty() && calib_.self_player_name != confirmed_profile_name) {
        // 用手机顶栏高置信真名自动修正历史被 M 图小字 OCR 污染的昵称并回写 calibration.json。
        calib_.self_player_name = confirmed_profile_name;
        if (!island_dir_.empty()) {
            (void)save_calibration(island_dir_ / "calibration.json", calib_);
        }
    }
    if (init_arrow.has_value()) {
        Vec2d p = meta_.px_to_tile(init_arrow->foot_px.x, init_arrow->foot_px.y);
        if (meta_.flat_max_zoom || meta_.bpp_used) {
            std::string unproj_log;
            if (unproject_map_height_parallax(grid_, p, &unproj_log) && !unproj_log.empty()) {
                PETIT_DBG_LOG(ctx, unproj_log);
            }
        }
        // 真实 BPP / 最大放大平面图下，M 图橙色箭头代表身体朝向 (body_yaw) 而非相机朝向 (camera_yaw)，
        // 二者可相差 ±60°~180°；初始锚点只锁位置，yaw_known 保持 false，由前探 A->B 真实位移反推并确认真相机航向。
        const bool trust_init_arrow_yaw = !(meta_.flat_max_zoom || meta_.bpp_used) && init_arrow->yaw_known;
        pose_.reset(p.x, p.y, init_arrow->yaw_deg, 0.15,
                    trust_init_arrow_yaw ? 3.0 : kUnanchoredSigmaYawDeg,
                    trust_init_arrow_yaw, /*has_anchor=*/true);
        reset_reprobe_calib_window(p.x, p.y, init_arrow->yaw_deg, trust_init_arrow_yaw, true);
    } else if (const auto c = find_center_walkable_tile(); c.has_value()) {
        // 临时地图中心绝不是真实地图观测锚点：has_anchor=false 防止首次真实重定位拿瞬移差值反推假航向。
        pose_.reset(c->center_x(), c->center_y(), 0.0, kUnanchoredSigmaXy, kUnanchoredSigmaYawDeg,
                    /*yaw_known=*/false, /*has_anchor=*/false);
        reset_reprobe_calib_window(c->center_x(), c->center_y(), 0.0, false, false);
    } else {
        pose_.reset(grid_.width() * 0.5, grid_.height() * 0.5, 0.0, kUnanchoredSigmaXy, kUnanchoredSigmaYawDeg,
                    /*yaw_known=*/false, /*has_anchor=*/false);
        reset_reprobe_calib_window(grid_.width() * 0.5, grid_.height() * 0.5, 0.0, false, false);
    }

    active_ = true;
    petit::detail::emit_info(
        ctx, "已挂载缓存地图（网格 " + std::to_string(grid_.width()) + "x" + std::to_string(grid_.height()) +
                 (init_arrow.has_value()
                      ? ("，已锚定=(" + std::to_string(static_cast<int>(std::lround(pose_.pose().x))) + "," +
                         std::to_string(static_cast<int>(std::lround(pose_.pose().y))) + ")")
                      : "，待重定位") +
                 (meta_.flat_max_zoom ? "，最大放大平面图" : "，全景图") + "）");
    publish_state("running", std::nullopt, {}, true);
    return true;
}

int NavSession::minimap_write_count() const noexcept {
    return state_writer_.has_value() ? state_writer_->write_count() : 0;
}

std::optional<double> NavSession::calibrated_deg_per_camera_px() const noexcept {
    if (active_ && calib_.yaw_calibrated && std::isfinite(calib_.deg_per_camera_px) &&
        calib_.deg_per_camera_px >= 0.08 && calib_.deg_per_camera_px <= 0.45) {
        return calib_.deg_per_camera_px;
    }
    return std::nullopt;
}

double NavSession::effective_deg_per_camera_px(int frame_height) const noexcept {
    if (const auto cal = calibrated_deg_per_camera_px(); cal.has_value()) {
        return *cal;
    }
    if (active_ && calib_loaded_from_file_ && std::isfinite(calib_.deg_per_camera_px) &&
        calib_.deg_per_camera_px >= 0.08 && calib_.deg_per_camera_px <= 0.45) {
        return calib_.deg_per_camera_px;
    }
    const int h = (frame_height > 0) ? frame_height : calib_frame_height_;
    if (h > 0) {
        return ::petit::resolve_effective_deg_per_camera_px720(h);
    }
    if (const auto g = ::petit::global_calibrated_deg_per_camera_px720(); g.has_value()) {
        return *g;
    }
    return (std::abs(calib_.deg_per_camera_px) > 1e-6) ? calib_.deg_per_camera_px : kFallbackDegPerCamPx;
}

bool NavSession::poll_overrides() {
    if (!active_ || !poll_overrides_if_updated(island_dir_, override_rev_, overrides_)) return false;
    // 热重载栅格前先校验整代缓存完整性（NAV-04），避免半写/跨代混读；失败则保留原 base_grid_ 仅重贴覆写。
    if (auto gen_ok = verify_island_generation(island_dir_); gen_ok.ok()) {
        if (auto reloaded = load_grid_bin(island_dir_ / "grid.bin");
            reloaded.ok() && !reloaded.value.empty()) {
            if (auto elev_res = load_grid_elevation_bin(
                    island_dir_ / "elevation.bin", reloaded.value.width, reloaded.value.height);
                elev_res.ok()) {
                reloaded.value.elevation = std::move(elev_res.value);
            }
            if (auto soft_res = load_grid_soft_cost_bin(
                    island_dir_ / "soft_cost.bin", reloaded.value.width, reloaded.value.height);
                soft_res.ok()) {
                reloaded.value.soft_cost = std::move(soft_res.value);
            }
            base_grid_ = std::move(reloaded.value);
        }
    }
    grid_ = WeightedTraversableGrid(base_grid_);
    grid_.apply_cell_overrides(overrides_.cell_overrides);
    // 融合栅格障碍与 objects.json 房屋/果树足迹，生成 O(WH) 分类精确 EDT 软斥力与硬安全走廊。
    grid_.refresh_soft_buffer();
    grid_.apply_classified_obstacle_clearance(objects_);
    init_obstacle_overlay();
    sync_obstacle_overlay_to_grid();
    return true;
}

Pose2D NavSession::record_motion(const Image& prev_frame, const Image& cur_frame, const MotionCommand& cmd) {
    if (!active_) return pose_.pose();
    VoObservation vo_obs{};
    const bool has_frames = !prev_frame.empty() && !cur_frame.empty();
    if (has_frames) vo_obs = vo_.estimate(prev_frame.view(), cur_frame.view());
    if (!cur_frame.empty()) ++frame_counter_;
    const double vo_disp_px = std::hypot(vo_obs.dx_px, vo_obs.dy_px);
    const double vo_static_thresh_px =
        (cmd.moving && cmd.dt_s >= 0.30 && !cmd.is_cliff_transition) ? 2.5 : 1.2;
    // 低纹理雪地/沙滩或稀疏噪声块严禁单拍 vo_zero_disp 直接冻结运动学位移，交由多帧 StallDetector 判定；
    // 兼容块匹配（inliers>0）与全图 Hann 相位相关回退（inliers==0 时按强相关峰值 response>=0.22 放行）。
    const bool vo_match_strong =
        (vo_obs.inliers > 0) ? (vo_obs.inliers >= 4 && vo_obs.inlier_ratio >= 0.50)
                             : (vo_obs.response >= 0.22);
    const bool vo_zero_disp = has_frames && vo_obs.valid && !vo_obs.match_failed &&
                              vo_obs.texture_score >= 0.28 && vo_match_strong &&
                              vo_disp_px < vo_static_thresh_px;
    // 防静态 HUD（左侧任务栏/摇杆/右按钮）误锁：在排除 HUD 边距与中央角色体的地面环带计算快速采样直方图；
    // 采用 p50 / p75 分位（保留 8% 飘雪对静止帧的鲁棒性，绝不放行顶墙穿模；同时上游 vo_zero_disp 已用
    // texture_score>=0.32 && inlier_ratio>=0.60 && inliers>=8 兜住纯白雪地高速奔跑失配帧）。
    bool ground_visually_moving = false;
    if (vo_zero_disp && cmd.moving &&
        prev_frame.width() == cur_frame.width() && prev_frame.height() == cur_frame.height() &&
        prev_frame.channels() >= 3 && cur_frame.channels() >= 3) {
        const int gw = prev_frame.width();
        const int gh = prev_frame.height();
        const int x0 = static_cast<int>(std::lround(gw * 0.24));
        const int x1 = static_cast<int>(std::lround(gw * 0.76));
        const int y0 = static_cast<int>(std::lround(gh * 0.22));
        const int y1 = static_cast<int>(std::lround(gh * 0.82));
        const int cx0 = static_cast<int>(std::lround(gw * 0.40));
        const int cx1 = static_cast<int>(std::lround(gw * 0.60));
        const int cy0 = static_cast<int>(std::lround(gh * 0.34));
        const int cy1 = static_cast<int>(std::lround(gh * 0.72));
        const int stride_p = std::max(1, prev_frame.channels());
        const int stride_c = std::max(1, cur_frame.channels());
        const int step_px = std::max(4, std::min(gw, gh) / 90);
        std::array<int, 256> diff_hist{};
        int sample_cnt = 0;
        for (int y = y0; y < y1; y += step_px) {
            const std::uint8_t* rp = prev_frame.row(y);
            const std::uint8_t* rc = cur_frame.row(y);
            const bool in_cy = (y >= cy0 && y < cy1);
            for (int x = x0; x < x1; x += step_px) {
                if (in_cy && x >= cx0 && x < cx1) continue;
                const std::uint8_t* pp = rp + static_cast<std::size_t>(x) * static_cast<std::size_t>(stride_p);
                const std::uint8_t* pc = rc + static_cast<std::size_t>(x) * static_cast<std::size_t>(stride_c);
                const int d = (std::abs(static_cast<int>(pp[0]) - static_cast<int>(pc[0])) +
                               std::abs(static_cast<int>(pp[1]) - static_cast<int>(pc[1])) +
                               std::abs(static_cast<int>(pp[2]) - static_cast<int>(pc[2]))) / 3;
                ++diff_hist[static_cast<std::size_t>(std::clamp(d, 0, 255))];
                ++sample_cnt;
            }
        }
        if (sample_cnt > 0) {
            const int p50_target = sample_cnt / 2;
            const int p75_target = (sample_cnt * 3) / 4;
            int acc = 0;
            int median_diff = 0;
            int p75_diff = 0;
            bool got_p50 = false;
            for (int v = 0; v < 256; ++v) {
                acc += diff_hist[static_cast<std::size_t>(v)];
                if (!got_p50 && acc > p50_target) {
                    median_diff = v;
                    got_p50 = true;
                }
                if (acc > p75_target) {
                    p75_diff = v;
                    break;
                }
            }
            if (median_diff >= 6 || p75_diff >= 12) {
                ground_visually_moving = true;
            }
        }
    }
    const bool vo_static_tick = vo_zero_disp && !ground_visually_moving;
    // 第一性原理裁切：未标定 px_to_tile_vo=0.015 在 3D 俯斜视角下误差极大，默认关闭平移融合，
    // 但保留无尺度依赖的旋转融合 (d_yaw_deg) 与 w_vo；若高纹理帧确认零像素位移 (vo_static_tick)，
    // 直接冻结当拍运动学位移积分，杜绝前 4 帧顶墙盲推“假到达”。
    VoObservation vo_for_pose = vo_obs;
    vo_for_pose.translation_enabled = calib_.vo_translation_calibrated;
    MotionCommand cmd_for_pose = cmd;
    if (vo_static_tick && std::abs(cmd.camera_dx_px) <= 5.0) {
        cmd_for_pose.moving = false;
    }
    const VoObservation* vo_ptr = has_frames ? &vo_for_pose : nullptr;
    const double prev_yaw = pose_.pose().yaw_deg;
    const bool zero_dpp = (std::abs(calib_.deg_per_camera_px) <= 1e-6);
    const double eff_dpp = zero_dpp ? kFallbackDegPerCamPx : calib_.deg_per_camera_px;
    Pose2D updated{};
    if (cmd_for_pose.camera_dx_px != 0.0 && zero_dpp) {
        CalibrationData eff = calib_;
        eff.deg_per_camera_px = kFallbackDegPerCamPx;
        updated = pose_.predict_and_fuse(cmd_for_pose, vo_ptr, eff);
    } else {
        updated = pose_.predict_and_fuse(cmd_for_pose, vo_ptr, calib_);
    }
    // 全向 360° 切向滑墙哨兵：实抓 cmd 150 证实 45° 斜撞崖墙/房屋时 100% 沿墙滑出（StallDetector 永不触发）。
    // 将预期地面光流方向 (-sin(rel), +cos(rel)) 与透视去压缩后的实测 VO 光流 (dx, 1.35*dy) 做余弦比对：
    // 任意推杆角下若画面有显著移动但实际光流偏离预期方向 >~63° (cos < 0.45)，连续 2 拍判定滑墙触发绕行/重定位。
    bool slide_suspect = false;
    if (has_frames && cmd.moving && !cmd.is_cliff_transition &&
        std::abs(cmd.camera_dx_px) <= 5.0 &&
        vo_obs.valid && !vo_obs.match_failed && vo_obs.texture_score >= 0.15) {
        const double raw_flow_mag = std::hypot(vo_obs.dx_px, vo_obs.dy_px);
        if (raw_flow_mag >= 5.0) {
            const double rel_rad = (std::isfinite(cmd.move_rel_deg) ? cmd.move_rel_deg : 0.0) * kDegToRad;
            const double exp_fx = -std::sin(rel_rad);
            const double exp_fy = std::cos(rel_rad);
            const double corr_dx = vo_obs.dx_px;
            const double corr_dy = vo_obs.dy_px * 1.35;
            const double corr_mag = std::hypot(corr_dx, corr_dy);
            const double cos_align = (corr_mag > 1e-6)
                                         ? ((corr_dx * exp_fx + corr_dy * exp_fy) / corr_mag)
                                         : 1.0;
            slide_suspect = (cos_align < 0.45);
        }
    }
    if (slide_suspect) {
        ++wall_slide_streak_;
    } else {
        wall_slide_streak_ = 0;
    }
    VoObservation vo_for_stall = vo_obs;
    if (ground_visually_moving) {
        vo_for_stall.valid = false;
        vo_for_stall.match_failed = true;
    }
    const bool stalled_now = stall_.update(cmd.moving, vo_for_stall) || (wall_slide_streak_ >= 2);
    if (stalled_now) {
        pose_.mark_stalled();
        reprobe_had_stall_ = true;
    }

    // 累计两次成功 M 图硬锚定间的有效运动量（排除静止/卡死拍），供 maybe_reprobe 在线校准速度与拉镜比例。
    const double dt = std::isfinite(cmd.dt_s) ? std::max(0.0, cmd.dt_s) : 0.0;
    const double cam_dx = std::isfinite(cmd.camera_dx_px) ? cmd.camera_dx_px : 0.0;
    if (cam_dx != 0.0) {
        reprobe_cam_drag_dx_ += cam_dx;
        reprobe_cam_drag_abs_dx_ += std::abs(cam_dx);
    }
    const double mag = (cmd.moving && std::isfinite(cmd.move_magnitude))
                           ? std::clamp(cmd.move_magnitude, 0.0, 1.0)
                           : 0.0;
    if (cmd.moving && dt > 0.0 && mag > 0.15 && !stalled_now && !vo_static_tick) {
        const double eff_speed = effective_motion_speed_tiles_s(calib_, mag, cmd.sprinting);
        const double eff_dt = compute_effective_motion_dt(cmd, calib_);
        const double post_yaw = normalize_angle_deg(prev_yaw + cam_dx * eff_dpp);
        const double rel_deg = std::isfinite(cmd.move_rel_deg) ? cmd.move_rel_deg : 0.0;
        const double move_rad = (post_yaw + rel_deg) * kDegToRad;
        const double step_kin = eff_speed * eff_dt;
        reprobe_pred_dx_tiles_ += step_kin * std::sin(move_rad);
        reprobe_pred_dy_tiles_ += -step_kin * std::cos(move_rad);
        reprobe_pred_dist_tiles_ += step_kin;
        if (cmd.sprinting) {
            reprobe_sprint_s_ += eff_dt;
        } else if (mag > 0.65) {
            // 仅外圈满速平台（>0.65）计入 v_walk 在线标定时长；内圈慢走单独记账防污染。
            reprobe_walk_s_ += eff_dt;
        } else {
            reprobe_slow_walk_s_ += eff_dt;
        }
    }
    (void)poll_overrides();
    publish_state(last_status_, last_goal_, last_path_, false);
    return updated;
}

Pose2D NavSession::record_yaw_delta(float delta_deg) {
    if (!active_ || !std::isfinite(delta_deg)) return pose_.pose();
    const bool zero_calib = (std::abs(calib_.deg_per_camera_px) <= 1e-6);
    const double deg_per_px = zero_calib ? kFallbackDegPerCamPx : calib_.deg_per_camera_px;
    MotionCommand cmd{};
    cmd.camera_dx_px = static_cast<double>(delta_deg) / deg_per_px;
    if (std::isfinite(cmd.camera_dx_px) && cmd.camera_dx_px != 0.0) {
        reprobe_cam_drag_dx_ += cmd.camera_dx_px;
        reprobe_cam_drag_abs_dx_ += std::abs(cmd.camera_dx_px);
    }
    Pose2D updated{};
    if (zero_calib) {
        CalibrationData eff = calib_;
        eff.deg_per_camera_px = deg_per_px;
        updated = pose_.predict_and_fuse(cmd, nullptr, eff);
    } else {
        updated = pose_.predict_and_fuse(cmd, nullptr, calib_);
    }
    publish_state(last_status_, last_goal_, last_path_, false);
    return updated;
}

void NavSession::flush_held_motion(TaskContext& ctx, VirtualJoystick& joy, bool release_after) {
    if (active_ && ctx.clock != nullptr && joy.is_multitouch() && joy.is_moving() &&
        last_hold_motion_clock_s_ >= 0.0) {
        const double now_s = ctx.clock->now_s();
        const double dt = std::clamp(now_s - last_hold_motion_clock_s_, 0.0, 2.5);
        if (dt > 0.005 && !stall_.is_stalled() && !stall_.last_sample_was_zero_motion()) {
            const double rel_deg = stick_angle_to_rel_deg(joy.current_angle_rad());
            const Image empty_img;
            const bool decoupled =
                options_.lock_camera_360_steering && (meta_.flat_max_zoom || meta_.bpp_used);
            MotionCommand fcmd{dt, true, false, rel_deg, 1.0, 0.0, /*is_fresh_start=*/false};
            fcmd.decoupled_kinematics = decoupled;
            (void)record_motion(empty_img, empty_img, fcmd);
        }
        last_hold_motion_clock_s_ = release_after ? -1.0 : now_s;
    } else if (release_after) {
        last_hold_motion_clock_s_ = -1.0;
    }
    if (release_after) {
        joy.release_move();
        prev_step_holding_ = false;
    }
}

bool NavSession::is_reprobe_due(const TaskContext& ctx, bool include_long_leg) const noexcept {
    if (!active_) return false;
    const double now_s = current_time_s(ctx.clock);
    const bool urgent = is_stalled() || (consecutive_jump_fails_ >= reprobe_policy_.jump_fail_thresh());
    const double gap_s = urgent
                             ? std::clamp(options_.min_reprobe_interval_s, 4.0, 12.0)
                             : std::max(4.0, options_.min_reprobe_interval_s);
    if ((now_s - last_reprobe_s_) + 1e-9 < gap_s) {
        return false;
    }
    const bool zero_periodic =
        options_.zero_periodic_reprobe && options_.lock_camera_360_steering &&
        (meta_.flat_max_zoom || meta_.bpp_used) && has_map_anchor() && camera_yaw_verified_;
    if (zero_periodic) {
        // 单次标定零周期重同步模式：仅在真实卡滞/滑墙或连续跳跃失败时触发开图复核。
        return urgent;
    }
    if (include_long_leg) {
        const double long_leg = std::max(10.0, options_.long_leg_reprobe_tiles);
        if (reprobe_pred_dist_tiles_ >= long_leg) {
            return true;
        }
    }
    const ReprobeSignals sig{pose_.pose().sigma_xy, events_since_reprobe_, consecutive_jump_fails_,
                             false, false};
    return reprobe_policy_.should_reprobe(sig);
}

bool NavSession::maybe_reprobe(TaskContext& ctx, bool stalled, bool target_missing, bool force) {
    if (!active_ || ctx.should_stop()) return false;
    const double now_s = current_time_s(ctx.clock);
    const bool urgent_stall = stalled || is_stalled();
    const bool emergency =
        urgent_stall || target_missing || (consecutive_jump_fails_ >= reprobe_policy_.jump_fail_thresh());
    // 常规周期重同步遵循 min_reprobe_interval_s（Low 档 120s），但真实碰墙卡滞/失联紧急复核不受 120s 冷却锁死（上限 12s）。
    const double eff_min_gap_s =
        emergency ? std::min(options_.min_reprobe_interval_s, 12.0) : options_.min_reprobe_interval_s;
    if (!force && eff_min_gap_s > 0.0 &&
        (now_s - last_reprobe_s_) + 1e-9 < eff_min_gap_s) {
        return false;
    }
    const bool zero_periodic =
        options_.zero_periodic_reprobe && options_.lock_camera_360_steering &&
        (meta_.flat_max_zoom || meta_.bpp_used) && has_map_anchor() && camera_yaw_verified_;
    if (!force && zero_periodic && !emergency) {
        return false;
    }
    const ReprobeSignals sig{pose_.pose().sigma_xy, events_since_reprobe_, consecutive_jump_fails_,
                             urgent_stall, target_missing};
    if (!force && !reprobe_policy_.should_reprobe(sig)) return false;

    bool opened = false;
    std::string confirmed_name;
    auto hit = reprobe_player_on_map(ctx, meta_, pose_.pose(), calib_,
                                     options_.assume_min_zoom, options_.manual_zoom_grace_s,
                                     &opened, pano_bgr_.view(), &confirmed_name);
    if (!opened) return false;
    last_reprobe_hit_yaw_known_ = false;
    if (!confirmed_name.empty() && calib_.self_player_name != confirmed_name) {
        calib_.self_player_name = confirmed_name;
        if (!island_dir_.empty()) {
            (void)save_calibration(island_dir_ / "calibration.json", calib_);
        }
    }
    ++map_open_count_;
    ++reprobe_count_;
    last_reprobe_s_ = current_time_s(ctx.clock);

    bool anchored = false;
    const double metric_pred_dist = reprobe_pred_dist_tiles_;
    double metric_actual_dist = 0.0;
    double metric_speed_ratio = 1.0;

    if (hit.has_value()) {
        // 已配置本机昵称但本次为单人 OCR 漏识降级定位（identity_confirmed=false）时，
        // 允许当轮引导，但禁止写入 calibration.json 持久化速度/拉镜标定，防止误污染长期参数。
        const bool identity_ok_for_calib =
            calib_.self_player_name.empty() || hit->identity_confirmed;
        hit->matched_name.clear();
        Vec2d real_t = meta_.px_to_tile(hit->foot_px.x, hit->foot_px.y);
        const bool had_stall = reprobe_had_stall_ || stalled || stall_.is_stalled();

        // 地图边界与未确认身份防跳变校准：未确认昵称的兜底箭头若瞬移超出 4σ + 2×预测步距，拒绝误锚定。
        if (!identity_ok_for_calib && reprobe_has_anchor_) {
            const double jump_dist = std::hypot(real_t.x - pose_.pose().x, real_t.y - pose_.pose().y);
            const double max_unverified_jump =
                std::max(12.0, 4.0 * pose_.pose().sigma_xy + reprobe_pred_dist_tiles_ * 2.0);
            if (jump_dist > max_unverified_jump) {
                petit::detail::emit_warn(ctx, "忽略异常远跳的未核验定位候选（保留航位推算并等待下次重定位）");
                publish_state(last_status_, last_goal_, last_path_, false);
                return false;
            }
        }
        double anchor_sigma_xy = 0.15;
        Vec2d raw_real_t = real_t;
        bool snapped_to_land = false;
        if (!grid_.empty()) {
            const bool out_of_grid =
                real_t.x < 0.0 || real_t.y < 0.0 ||
                real_t.x >= static_cast<double>(grid_.width()) ||
                real_t.y >= static_cast<double>(grid_.height());
            real_t.x = std::clamp(real_t.x, 0.0, std::max(0.0, static_cast<double>(grid_.width()) - 1e-3));
            real_t.y = std::clamp(real_t.y, 0.0, std::max(0.0, static_cast<double>(grid_.height()) - 1e-3));
            if (!out_of_grid && (meta_.flat_max_zoom || meta_.bpp_used)) {
                std::string unproj_log;
                if (unproject_map_height_parallax(grid_, real_t, &unproj_log) && !unproj_log.empty()) {
                    PETIT_DBG_LOG(ctx, unproj_log);
                }
            }
            raw_real_t = real_t;
            const int agx = static_cast<int>(std::floor(real_t.x));
            const int agy = static_cast<int>(std::floor(real_t.y));
            if (!out_of_grid && grid_.cell_kind(agx, agy) == GridCellKind::WaterDeep) {
                bool near_walkable_shore = false;
                Vec2d nearest_land_pt = real_t;
                double nearest_land_d2 = std::numeric_limits<double>::infinity();
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const int nx = agx + dx;
                        const int ny = agy + dy;
                        if (grid_.in_bounds(nx, ny) && grid_.is_walkable(nx, ny)) {
                            near_walkable_shore = true;
                            const double lx = static_cast<double>(nx) + 0.5;
                            const double ly = static_cast<double>(ny) + 0.5;
                            const double d2 = (lx - real_t.x) * (lx - real_t.x) + (ly - real_t.y) * (ly - real_t.y);
                            if (d2 < nearest_land_d2) {
                                nearest_land_d2 = d2;
                                nearest_land_pt = {lx, ly};
                            }
                        }
                    }
                }
                const double deep_jump_dist =
                    reprobe_has_anchor_
                        ? std::hypot(real_t.x - pose_.pose().x, real_t.y - pose_.pose().y)
                        : 0.0;
                // 物理约束：无陆地邻接的深海内部绝不可站立（必拒）；
                // 若紧贴陆地（near_walkable_shore==true）：未核验身份的远跳 >10 格仍严拒，
                // 但已通过昵称身份核验的真锚点（identity_ok_for_calib）仅因斜角视差落入贴岸水格时，
                // 必须吸附到最近邻陆地格并采信，绝不抛弃真锚点放任死算漂移数十格！
                if (!near_walkable_shore || (!identity_ok_for_calib && deep_jump_dist > 10.0)) {
                    PETIT_DBG_LOG(ctx, "[NAV_ANCHOR_REJECT] deep_water tile=(" + std::to_string(real_t.x) + "," +
                                           std::to_string(real_t.y) + ") near_land=" +
                                           std::to_string(near_walkable_shore ? 1 : 0) +
                                           " res=" + std::to_string(deep_jump_dist));
                    publish_state(last_status_, last_goal_, last_path_, false);
                    return false;
                }
                real_t = nearest_land_pt;
                snapped_to_land = true;
                // 贴岸 1 格涉水区放宽置信度以促使尽快再次校准。
                anchor_sigma_xy = 0.65;
            } else if (out_of_grid) {
                anchor_sigma_xy = 0.65;
            }
        }

        // 先使用未吸附的原始亚像素坐标 raw_real_t 执行硬闭环与位移反推，避免贴岸 1 格整格吸附引入 ±7° 永久航向偏置；
        // 反推锁定精确 camera_yaw 后，若发生贴岸吸附再仅将位置对齐至最近陆地格中心供 A* 起步。
        last_reprobe_hit_yaw_deg_ = hit->yaw_deg;
        last_reprobe_hit_yaw_known_ = hit->yaw_known;
        if (hit->yaw_known) {
            last_body_yaw_deg_ = normalize_angle_deg(hit->yaw_deg);
            has_last_body_yaw_ = true;
        }
        const bool anchor_yaw_known = !(meta_.flat_max_zoom || meta_.bpp_used) && hit->yaw_known;
        const double pre_x = pose_.pose().x;
        const double pre_y = pose_.pose().y;
        pose_.apply_map_anchor(raw_real_t.x, raw_real_t.y, hit->yaw_deg,
                               snapped_to_land ? 0.20 : anchor_sigma_xy,
                               anchor_yaw_known ? 3.0 : 35.0, anchor_yaw_known);
        if (snapped_to_land) {
            pose_.set_position_preserving_yaw(real_t.x, real_t.y, anchor_sigma_xy);
        }
        const double pos_res = std::hypot(real_t.x - pre_x, real_t.y - pre_y);
        if (!pose_.pose().yaw_known || (pos_res > 5.0 && !pose_.last_yaw_inferred())) {
            camera_yaw_verified_ = false;
        }
        PETIT_DBG_LOG(ctx, "[NAV_ANCHOR] tile=(" + std::to_string(real_t.x) + "," + std::to_string(real_t.y) +
                               ") hit_yaw=" + std::to_string(hit->yaw_deg) +
                               " est_yaw=" + std::to_string(pose_.pose().yaw_deg) +
                               " inferred=" + std::to_string(pose_.last_yaw_inferred() ? 1 : 0) +
                               " locked=" + std::to_string(pose_.last_yaw_locked() ? 1 : 0) +
                               " yaw_ok=" + std::to_string(pose_.pose().yaw_known ? 1 : 0) +
                               " res=" + std::to_string(pos_res) +
                               " sig=" + std::to_string(anchor_sigma_xy));
        const double eff_new_yaw = pose_.pose().yaw_deg;
        const bool eff_new_yaw_known =
            pose_.last_yaw_inferred() || (!pose_.last_yaw_locked() && anchor_yaw_known && pose_.pose().yaw_known);

        if (reprobe_has_anchor_ && identity_ok_for_calib) {
            const double dist_actual = std::hypot(real_t.x - reprobe_anchor_x_, real_t.y - reprobe_anchor_y_);
            metric_actual_dist = dist_actual;
            const double pred_dist = reprobe_pred_dist_tiles_;
            const double pred_net = std::hypot(reprobe_pred_dx_tiles_, reprobe_pred_dy_tiles_);
            const double ratio_actual_pred = dist_actual / std::max(0.1, pred_dist);
            metric_speed_ratio = (pred_dist >= 0.1) ? (dist_actual / pred_dist) : 1.0;

            // 严控在线反推入池条件：无卡阻/绕障、纯步行（未混入冲刺）、有效直行（排除 L 形/折返），
            // 放宽实测与预测位移比至 [0.20, 5.5]，确保旧默认 1.30 面对 BPP 真实 4.825 (比值 3.71) 仍能收敛。
            const bool straight_path =
                (pred_dist >= 0.1) && ((pred_net / std::max(1e-6, pred_dist)) >= 0.85);
            // BPP 缓存已预置实抓稳态物理先验（4.825 / 0.215），要求更长直行基线避免短步死区噪声拽偏参数。
            const double min_walk_dist = meta_.bpp_used ? 4.0 : 1.0;
            const double min_walk_s = meta_.bpp_used ? 1.2 : 0.45;
            const bool valid_walk_sample =
                !had_stall &&
                reprobe_sprint_s_ <= 0.05 &&
                reprobe_slow_walk_s_ <= 0.05 &&
                dist_actual >= min_walk_dist &&
                reprobe_walk_s_ >= min_walk_s &&
                straight_path &&
                ratio_actual_pred >= 0.20 && ratio_actual_pred <= 5.5;

            double expected_dyaw = 0.0;
            double measured_dyaw = 0.0;
            bool yaw_sample_valid = false;
            const double min_cam_drag_px = meta_.bpp_used ? 90.0 : 60.0;
            const double min_yaw_dist = meta_.bpp_used ? 4.0 : 1.0;
            const bool yaw_baseline_ok = !pose_.last_yaw_inferred() || dist_actual >= min_yaw_dist;
            if (reprobe_anchor_yaw_known_ && eff_new_yaw_known && yaw_baseline_ok &&
                std::abs(reprobe_cam_drag_dx_) >= min_cam_drag_px &&
                std::abs(reprobe_cam_drag_dx_) >= 0.85 * std::max(1e-6, reprobe_cam_drag_abs_dx_)) {
                const double exp_dy = reprobe_cam_drag_dx_ * calib_.deg_per_camera_px;
                const double meas_dy = angle_diff_deg(eff_new_yaw, reprobe_anchor_yaw_);
                if (std::abs(exp_dy) >= 8.0 && std::abs(exp_dy) <= 150.0 && (exp_dy * meas_dy) > 0.0) {
                    const double obs_dpp =
                        std::clamp(std::abs(meas_dy) / std::abs(reprobe_cam_drag_dx_), 0.08, 0.45);
                    expected_dyaw = exp_dy;
                    measured_dyaw = (exp_dy >= 0.0 ? 1.0 : -1.0) * obs_dpp * std::abs(reprobe_cam_drag_dx_);
                    yaw_sample_valid = true;
                }
            }

            if (valid_walk_sample) {
                const double obs_v_walk = std::clamp(dist_actual / reprobe_walk_s_, 0.5, 8.0);
                sanitize_calibration(calib_);
                if (!calib_.speed_calibrated && !meta_.bpp_used) {
                    // 仅非 BPP 未知尺度缓存允许首次大步自举；BPP 缓存统一走稳健阻尼 EMA。
                    const double ratio = std::clamp(obs_v_walk / std::max(0.5, calib_.v_walk), 0.25, 5.5);
                    calib_.v_walk = std::clamp(calib_.v_walk * (0.35 + 0.65 * ratio), 0.5, 8.0);
                    calib_.v_sprint = std::clamp(calib_.v_walk * 1.3985, calib_.v_walk, 12.0);
                    calib_.v_slow_walk = std::clamp(calib_.v_walk * (0.80 / 2.895), 0.25, calib_.v_walk);
                    if (yaw_sample_valid) {
                        ema_update_calibration(calib_, 0.0, 0.0, expected_dyaw, measured_dyaw, 0.15, false);
                    }
                } else {
                    const double expected_walk_dist = std::max(2.0, calib_.v_walk * reprobe_walk_s_);
                    const double measured_walk_dist = expected_walk_dist * (obs_v_walk / std::max(0.5, calib_.v_walk));
                    ema_update_calibration(calib_,
                                           expected_walk_dist,
                                           measured_walk_dist,
                                           expected_dyaw,
                                           measured_dyaw,
                                           /*alpha=*/meta_.bpp_used ? 0.15 : 0.25,
                                           /*sprinting=*/false);
                }
                calib_.speed_calibrated = true;
                if (yaw_sample_valid) {
                    calib_.yaw_calibrated = true;
                    ::petit::set_global_calibrated_deg_per_camera_px720(calib_.deg_per_camera_px);
                }
                sanitize_calibration(calib_);
                if (!island_dir_.empty()) {
                    (void)save_calibration(island_dir_ / "calibration.json", calib_);
                }
            } else if (pose_.last_yaw_inferred() && yaw_sample_valid) {
                // 即便步距未达测速门槛，只要刚用真实位移反推出真实 camera_yaw 且存在有效单向拉镜，
                // 仍可独立在线校准 deg_per_camera_px，摆脱对身体箭头的依赖。
                sanitize_calibration(calib_);
                ema_update_calibration(calib_,
                                       0.0,
                                       0.0,
                                       expected_dyaw,
                                       measured_dyaw,
                                       /*alpha=*/0.25,
                                       /*sprinting=*/false);
                calib_.yaw_calibrated = true;
                sanitize_calibration(calib_);
                ::petit::set_global_calibrated_deg_per_camera_px720(calib_.deg_per_camera_px);
                if (!island_dir_.empty()) {
                    (void)save_calibration(island_dir_ / "calibration.json", calib_);
                }
            }
        }

        reset_reprobe_calib_window(real_t.x, real_t.y, pose_.pose().yaw_deg, pose_.pose().yaw_known, true);
        events_since_reprobe_ = 0;
        consecutive_jump_fails_ = 0;
        stall_.reset();
        flat_stall_steps_ = 0;
        anchored = true;
    }

    const double fps = static_cast<double>(frame_counter_) / std::max(1e-3, last_reprobe_s_ - run_start_s_);
    const int done_n = (targets_done_override_ >= 0) ? targets_done_override_ : events_total_;
    // 严格隐私：METRIC 仅输出不透明哈希键与纯数值对齐遥测，绝不泄露原始岛屿名/昵称/UID。
    {
        JsonValue o = JsonValue::object();
        o.set("island_id", opaque_island_key_);
        o.set("revision", override_rev_);
        o.set("targets_total", targets_total_);
        o.set("targets_done", done_n);
        o.set("active_zone_count", count_active_zones(task_tag_));
        o.set("sigma_xy", pose_.pose().sigma_xy);
        o.set("reprobes", reprobe_count_);
        o.set("fps", fps);
        o.set("pred_dist", metric_pred_dist);
        o.set("actual_dist", metric_actual_dist);
        o.set("speed_ratio", metric_speed_ratio);
        o.set("v_walk", calib_.v_walk);
        o.set("deg_per_camera_px", calib_.deg_per_camera_px);
        ::petit::common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); }).emit_metric_json(o);
    }
    publish_state(last_status_, last_goal_, last_path_, false);
    return anchored;
}

void NavSession::notify_event_completed() {
    if (!active_) return;
    ++events_since_reprobe_;
    ++events_total_;
    pose_.mark_target_completed();
}

void NavSession::set_progress_counts(int targets_total,
                                     int targets_done,
                                     std::vector<std::string> tsp_order) {
    targets_total_ = std::max(0, targets_total);
    targets_done_override_ = std::max(0, targets_done);
    tsp_order_ = std::move(tsp_order);
}

bool NavSession::record_jump_fail_at_cell(int gx, int gy) {
    reprobe_had_stall_ = true;
    const int count = ++jump_cell_fails_[{gx, gy}];
    if (count >= WeightedTraversableGrid::kJumpFailBlacklistThreshold) {
        (void)grid_.block_jump_cell_edges(gx, gy);
        return true;
    }
    return false;
}

void NavSession::reset_jump_fail_at_cell(int gx, int gy) {
    jump_cell_fails_.erase({gx, gy});
}

bool NavSession::learn_flat_obstacle_cell(TaskContext& ctx, int gx, int gy) {
    if (!active_ || grid_.empty() || !grid_.in_bounds(gx, gy)) {
        return false;
    }
    const Pose2D cur = pose_.pose();
    if (!pose_.has_anchor() || !std::isfinite(cur.sigma_xy) || cur.sigma_xy > 0.60) {
        return false;
    }
    const int self_gx = static_cast<int>(std::floor(cur.x));
    const int self_gy = static_cast<int>(std::floor(cur.y));
    if (gx == self_gx && gy == self_gy) {
        return false;
    }
    if (grid_.cell_kind(gx, gy) != GridCellKind::Walkable) {
        return false;
    }
    // 严格保护楼梯/桥梁出入口与窄通道两端 3x3 豁免区，防止误标永久封死咽喉通路。
    if (obstacle_overlay_ != nullptr && obstacle_overlay_->is_protected(gx, gy)) {
        return false;
    }
    for (const auto& ov : overrides_.cell_overrides) {
        if (ov.gx == gx && ov.gy == gy) {
            if (ov.kind == "walkable") {
                return false;
            }
            if (ov.kind == "blocked") {
                grid_.set_cell_kind(gx, gy, GridCellKind::Blocked);
                base_grid_.set(gx, gy, GridCellKind::Blocked);
                (void)grid_.block_jump_cell_edges(gx, gy);
                return false;
            }
        }
    }
    const int hits = ++learned_obstacle_hits_[{gx, gy}];
    if (obstacle_overlay_ != nullptr) {
        const std::int64_t now_ms = current_epoch_ms();
        ObstacleContact contact{};
        contact.hit_gx = gx;
        contact.hit_gy = gy;
        contact.radius = 0;
        contact.scope = ObstacleBlockScope::Session;
        contact.expires_at_ms = std::numeric_limits<std::int64_t>::max();
        contact.evidence_id = "flat_stall_hit_" + std::to_string(hits);
        (void)obstacle_overlay_->record(contact, {{self_gx, self_gy}}, now_ms);
    }
    if (hits < 2) {
        return false;
    }
    grid_.set_cell_kind(gx, gy, GridCellKind::Blocked);
    base_grid_.set(gx, gy, GridCellKind::Blocked);
    grid_.refresh_soft_buffer();
    sync_obstacle_overlay_to_grid();
    (void)grid_.block_jump_cell_edges(gx, gy);
    constexpr std::size_t kMaxPersistedCellOverrides = 200u;
    if (overrides_.cell_overrides.size() < kMaxPersistedCellOverrides) {
        overrides_.cell_overrides.push_back(CellOverride{gx, gy, "blocked"});
        if (overrides_.island_id.empty()) {
            overrides_.island_id = island_id_;
        }
        // 不递增 overrides_.revision：revision 专用于检测地图编辑器的外部人工改图热重载，
        // 自学习障碍直接静默落盘即可，避免巡逻任务误判为人工改图而重置当前路点游标。
        if (!island_dir_.empty()) {
            (void)save_user_overrides(island_dir_ / "user_overrides.json", overrides_);
        }
    }
    PETIT_DBG_LOG(ctx, "[NAV_LEARN_OBS] tile=(" + std::to_string(gx) + "," + std::to_string(gy) +
                           ") hits=" + std::to_string(hits) +
                           " sigma=" + std::to_string(cur.sigma_xy) +
                           " total_ov=" + std::to_string(overrides_.cell_overrides.size()));
    return true;
}

bool NavSession::record_dynamic_obstacle_hit(TaskContext& ctx,
                                             int gx,
                                             int gy,
                                             int radius,
                                             ObstacleBlockScope scope,
                                             std::string_view evidence_id,
                                             std::optional<double> soft_seconds,
                                             std::int64_t ttl_ms) {
    if (!active_ || obstacle_overlay_ == nullptr || grid_.empty() || !grid_.in_bounds(gx, gy)) {
        return false;
    }
    const Pose2D cur = pose_.pose();
    if (!pose_.has_anchor() || !std::isfinite(cur.sigma_xy) || cur.sigma_xy > 1.2) {
        return false;
    }
    const int self_gx = static_cast<int>(std::floor(cur.x));
    const int self_gy = static_cast<int>(std::floor(cur.y));
    if (gx == self_gx && gy == self_gy) {
        return false;
    }
    for (const auto& ov : overrides_.cell_overrides) {
        if (ov.gx == gx && ov.gy == gy && ov.kind == "walkable") {
            return false;
        }
    }
    const std::int64_t now_ms = current_epoch_ms();
    ObstacleContact contact{};
    contact.hit_gx = gx;
    contact.hit_gy = gy;
    contact.radius = std::clamp(radius, 0, 1);
    contact.scope = scope;
    contact.expires_at_ms =
        (ttl_ms > 0 && now_ms <= std::numeric_limits<std::int64_t>::max() - ttl_ms)
            ? (now_ms + ttl_ms)
            : std::numeric_limits<std::int64_t>::max();
    contact.evidence_id = evidence_id.empty() ? std::string("runtime_collision") : std::string(evidence_id);
    contact.soft_seconds = soft_seconds;

    auto res = obstacle_overlay_->record(contact, {{self_gx, self_gy}}, now_ms);
    if (!res.ok()) {
        return false;
    }
    grid_.apply_obstacle_snapshot(res.value);
    PETIT_DBG_LOG(ctx, "[NAV_DYN_OBS] tile=(" + std::to_string(gx) + "," + std::to_string(gy) +
                           ") r=" + std::to_string(contact.radius) +
                           " scope=" + std::to_string(static_cast<int>(scope)) +
                           " ver=" + std::to_string(res.value.version));
    return true;
}

bool NavSession::block_directed_step(int from_gx, int from_gy, int to_gx, int to_gy) {
    if (!active_ || grid_.empty()) {
        return false;
    }
    const DirectedGridStep step{from_gx, from_gy, to_gx, to_gy};
    bool added = grid_.blacklist_directed_step(step);
    if (obstacle_overlay_ != nullptr) {
        auto res = obstacle_overlay_->block_directed_step(step);
        if (res.ok()) {
            added = added || res.value;
            sync_obstacle_overlay_to_grid();
        }
    }
    return added;
}

void NavSession::end_obstacle_sweep() {
    if (!active_ || obstacle_overlay_ == nullptr) {
        return;
    }
    obstacle_overlay_->end_sweep();
    sync_obstacle_overlay_to_grid();
}

void NavSession::reset_obstacle_session(bool keep_persisted) {
    if (!active_ || obstacle_overlay_ == nullptr) {
        return;
    }
    obstacle_overlay_->reset_session(keep_persisted);
    sync_obstacle_overlay_to_grid();
}

void NavSession::init_obstacle_overlay() {
    if (base_grid_.empty()) {
        obstacle_overlay_.reset();
        return;
    }
    SessionObstacleOverlayConfig cfg{};
    cfg.island_id = island_id_;
    cfg.map_revision = meta_.updated_at;
    if (!island_dir_.empty()) {
        cfg.persistence_path = island_dir_ / "learned_obstacles.json";
    }
    cfg.confirmation_count = 2;
    for (const auto& ov : overrides_.cell_overrides) {
        if (ov.kind == "walkable") {
            cfg.retreat_cells.push_back(Point{ov.gx, ov.gy});
        }
    }
    obstacle_overlay_ = std::make_unique<SessionObstacleOverlay>(base_grid_, std::move(cfg));
}

void NavSession::sync_obstacle_overlay_to_grid() {
    if (obstacle_overlay_ == nullptr || grid_.empty()) {
        return;
    }
    grid_.apply_obstacle_snapshot(obstacle_overlay_->snapshot(current_epoch_ms()));
}

void NavSession::publish_state(std::string_view status,
                               std::optional<TileCoord> goal,
                               const std::vector<TileCoord>& path,
                               bool force,
                               std::string_view custom_target_id,
                               std::string_view phase_override) {
    if (!active_ || !state_writer_.has_value()) return;
    if (status.data() != last_status_.data() || status.size() != last_status_.size()) {
        last_status_.assign(status.data(), status.size());
    }
    last_goal_ = goal;
    if (&path != &last_path_) last_path_ = path;

    MinimapStateSnapshot s{};
    s.island_id = island_id_;
    s.revision = override_rev_;
    s.pano_w = meta_.pano_w;
    s.pano_h = meta_.pano_h;
    s.pano_updated_at = meta_.updated_at;
    s.phase = phase_override.empty() ? derive_phase_from_status(last_status_) : std::string(phase_override);
    s.player_x = pose_.pose().x;
    s.player_y = pose_.pose().y;
    s.player_yaw_deg = pose_.pose().yaw_deg;
    s.sigma_xy = pose_.pose().sigma_xy;
    s.w_vo = pose_.pose().w_vo;
    if (!custom_target_id.empty()) {
        s.target_id.assign(custom_target_id.data(), custom_target_id.size());
    } else if (goal.has_value()) {
        s.target_id = "tile_" + std::to_string(goal->gx) + "_" + std::to_string(goal->gy);
    }
    s.active_path.reserve(path.size());
    for (const auto& t : path) s.active_path.push_back({t.center_x(), t.center_y()});
    s.tsp_order = tsp_order_;
    s.targets_total = targets_total_;
    s.targets_done = (targets_done_override_ >= 0) ? targets_done_override_ : events_total_;
    s.status = last_status_;
    s.updated_at_ms = current_epoch_ms();
    (void)state_writer_->publish(s, current_time_s(clock_), force);
}

bool NavSession::is_point_allowed(float tx, float ty, std::string_view task_tag) const {
    if (!active_ || grid_.empty() || !std::isfinite(tx) || !std::isfinite(ty)) return false;
    const double dx = static_cast<double>(tx);
    const double dy = static_cast<double>(ty);
    const int gx = static_cast<int>(std::floor(dx));
    const int gy = static_cast<int>(std::floor(dy));
    if (!grid_.in_bounds(gx, gy) || !grid_.is_walkable(gx, gy)) return false;

    const std::string_view tag = effective_task_tag(task_tag);
    if (overrides_.zone_mode != "ignore") {
        bool has_inc = false;
        bool in_inc = false;
        for (const auto& z : overrides_.include_zones) {
            if (!z.matches_task(tag)) continue;
            has_inc = true;
            if (z.contains(dx, dy)) {
                in_inc = true;
                break;
            }
        }
        if (has_inc && !in_inc) return false;
    }
    for (const auto& z : overrides_.exclude_zones) {
        if (z.matches_task(tag) && z.contains(dx, dy)) return false;
    }
    return true;
}

bool NavSession::has_zone_constraints(std::string_view task_tag) const {
    return active_ && count_active_zones(effective_task_tag(task_tag)) > 0;
}

std::optional<TileCoord> NavSession::find_nearest_allowed_tile(float tx, float ty, std::string_view task_tag) const {
    if (!active_ || grid_.empty() || !std::isfinite(tx) || !std::isfinite(ty)) return std::nullopt;
    return scan_nearest_tile(grid_, tx, ty, [&](int gx, int gy, bool& pref) {
        if (!is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, task_tag)) return false;
        pref = !grid_.requires_jump(gx, gy);
        return true;
    });
}

std::optional<TileCoord> NavSession::find_nearest_building_approach_tile(TileCoord near) const {
    if (!active_ || grid_.empty()) return std::nullopt;
    const double qx = near.center_x();
    const double qy = near.center_y();
    std::optional<TileCoord> best;
    double best_d2 = std::numeric_limits<double>::infinity();
    auto consider = [&](int gx, int gy) {
        if (!grid_.in_bounds(gx, gy) ||
            !is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, task_tag_)) {
            return;
        }
        const double dx = static_cast<double>(gx) + 0.5 - qx;
        const double dy = static_cast<double>(gy) + 0.5 - qy;
        const double d2 = dx * dx + dy * dy;
        if (d2 + 1e-9 < best_d2) {
            best_d2 = d2;
            best = TileCoord{gx, gy};
        }
    };

    for (const auto& obj : objects_) {
        if (obj.removed || (obj.species != "building" && obj.species != "landmark")) continue;
        if (obj.approach_x != 0.0 || obj.approach_y != 0.0) {
            consider(static_cast<int>(std::floor(obj.approach_x)), static_cast<int>(std::floor(obj.approach_y)));
        }
        if (const auto spot = select_approach_xy(grid_, obj, 3); spot.has_value()) consider(spot->gx, spot->gy);
    }
    if (best.has_value()) return best;

    return scan_nearest_tile(grid_, qx, qy, [&](int gx, int gy, bool& pref) {
        if (!grid_.is_walkable(gx, gy)) return false;
        const auto [adj8, adj4] = grid_detail::check_grid_adj_kind(grid_, gx, gy, GridCellKind::Building);
        if (!adj8 || !is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, task_tag_)) {
            return false;
        }
        pref = adj4;
        return true;
    });
}

void NavSession::set_dock_mask(std::vector<std::uint8_t> dock_mask) {
    dock_mask_ = std::move(dock_mask);
}

void NavSession::set_beach_mask(std::vector<std::uint8_t> beach_mask) {
    beach_mask_ = std::move(beach_mask);
}

DockDepartureResult NavSession::plan_dock_departure(std::optional<Point> start_override) const {
    if (!active_ || grid_.empty()) {
        DockDepartureResult empty{};
        empty.failure_reason = "SessionInactive";
        return empty;
    }
    const Point start = start_override.value_or(Point{
        std::clamp(static_cast<int>(std::floor(pose_.pose().x)), 0, grid_.width() - 1),
        std::clamp(static_cast<int>(std::floor(pose_.pose().y)), 0, grid_.height() - 1),
    });
    DockDepartureGridInput in{};
    in.grid = &grid_.data();
    in.dock_mask = dock_mask_;
    in.beach_mask = beach_mask_;
    in.meters_per_cell = meta_.bpp_used ? 0.6 : 0.6;
    std::optional<ObstacleSnapshot> obs_snap;
    if (obstacle_overlay_ != nullptr) {
        obs_snap = obstacle_overlay_->snapshot(current_epoch_ms());
    }
    return find_dock_departure(in, start, obs_snap.has_value() ? &(*obs_snap) : nullptr);
}

bool NavSession::is_on_dock_area(std::optional<Point> cell_override) const {
    const auto dep = plan_dock_departure(cell_override);
    return dep.started_on_dock;
}

bool NavSession::is_in_dock_safety_apron(int gx, int gy) const {
    const auto dep = plan_dock_departure(Point{gx, gy});
    return dep.is_in_safety_apron(gx, gy);
}

void NavSession::ensure_dock_policy_cache() const {
    const std::uint64_t ver = grid_.geometry_version();
    if (cached_dock_version_ == ver) {
        return;
    }
    cached_dock_version_ = ver;
    cached_dock_has_cells_ = false;
    cached_dock_forbidden_.clear();
    cached_dock_apron_soft_.clear();
    if (grid_.empty()) {
        return;
    }
    DockDepartureGridInput in{};
    in.grid = &grid_.data();
    in.dock_mask = dock_mask_;
    in.beach_mask = beach_mask_;
    in.meters_per_cell = 0.6;
    const DockDepartureResult dep = find_dock_departure(in, Point{0, 0}, nullptr);
    if (dep.forbidden_dock.empty() && dep.safety_apron.empty()) {
        return;
    }
    const int w = grid_.width();
    const int h = grid_.height();
    const std::size_t n = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    cached_dock_forbidden_.assign(n, 0u);
    for (const auto& [gx, gy] : dep.forbidden_dock) {
        if (grid_.in_bounds(gx, gy)) {
            cached_dock_forbidden_[static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) +
                                   static_cast<std::size_t>(gx)] = 1u;
            cached_dock_has_cells_ = true;
        }
    }
    if (!dep.safety_apron.empty()) {
        cached_dock_apron_soft_.assign(n, 0.0f);
        for (const auto& [gx, gy] : dep.safety_apron) {
            if (grid_.in_bounds(gx, gy) && grid_.is_walkable(gx, gy)) {
                cached_dock_apron_soft_[static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) +
                                        static_cast<std::size_t>(gx)] =
                    static_cast<float>(kDockSafetyApronPenaltyCost);
            }
        }
    }
}

std::vector<TileCoord> NavSession::plan_path_to(TileCoord goal, bool allow_cliff_jump) const {
    if (!active_ || grid_.empty() || !grid_.in_bounds(goal.gx, goal.gy) || !grid_.is_walkable(goal.gx, goal.gy)) {
        return {};
    }
    if (!allow_cliff_jump && grid_.requires_jump(goal.gx, goal.gy)) return {};

    const int w = grid_.width();
    const Point raw_start{
        std::clamp(static_cast<int>(std::floor(pose_.pose().x)), 0, w - 1),
        std::clamp(static_cast<int>(std::floor(pose_.pose().y)), 0, grid_.height() - 1),
    };
    const bool coastal_profile =
        (profile_ == NavTaskProfile::CoastalFishing || profile_ == NavTaskProfile::CoastalPickup ||
         profile_ == NavTaskProfile::TongsCatch || profile_ == NavTaskProfile::NavigateToCoast);
    bool apply_dock_policy = false;
    if (coastal_profile) {
        ensure_dock_policy_cache();
        if (cached_dock_has_cells_) {
            const std::size_t sidx = static_cast<std::size_t>(raw_start.y) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(raw_start.x);
            const std::size_t gidx = static_cast<std::size_t>(goal.gy) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(goal.gx);
            // 仅当起终点均不在码头本体时施加缓存禁码头 + 4 格安全围裙路由加罚，零整图拷贝与零重复腐蚀。
            if (cached_dock_forbidden_[sidx] == 0u && cached_dock_forbidden_[gidx] == 0u) {
                apply_dock_policy = true;
            }
        }
    }

    auto snap_start_with = [&](const AStarQueryOptions& qopt) -> Point {
        auto ok_cell = [&](int gx, int gy) -> bool {
            if (!grid_.in_bounds(gx, gy) || !grid_.is_walkable(gx, gy)) return false;
            if (!qopt.allow_cliff_jump && grid_.requires_jump(gx, gy)) return false;
            const std::size_t idx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(gx);
            if (qopt.forbidden_mask != nullptr && idx < qopt.forbidden_mask->size() &&
                (*qopt.forbidden_mask)[idx] != 0u) {
                return false;
            }
            if (qopt.cell_allowed && !qopt.cell_allowed(gx, gy)) return false;
            return true;
        };
        if (ok_cell(raw_start.x, raw_start.y)) return raw_start;
        Point best = raw_start;
        double best_d = kInfCost;
        for (int rad = 1; rad <= 8; ++rad) {
            for (int dy = -rad; dy <= rad; ++dy) {
                for (int dx = -rad; dx <= rad; ++dx) {
                    if (std::max(std::abs(dx), std::abs(dy)) != rad) continue;
                    const int nx = raw_start.x + dx;
                    const int ny = raw_start.y + dy;
                    if (!ok_cell(nx, ny)) continue;
                    const double d = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
                    if (d < best_d) {
                        best_d = d;
                        best = Point{nx, ny};
                    }
                }
            }
            if (std::isfinite(best_d)) return best;
        }
        return raw_start;
    };

    AStarQueryOptions base_opt{};
    base_opt.allow_diagonal = true;
    base_opt.allow_cliff_jump = allow_cliff_jump;
    base_opt.enforce_clearance_pass1 = true;
    if (apply_dock_policy) {
        base_opt.forbidden_mask = &cached_dock_forbidden_;
        if (!cached_dock_apron_soft_.empty()) {
            base_opt.min_soft_mask = &cached_dock_apron_soft_;
        }
    }

    AStarResult res{};
    if (has_zone_constraints(task_tag_) &&
        is_point_allowed(static_cast<float>(goal.center_x()), static_cast<float>(goal.center_y()), task_tag_)) {
        AStarQueryOptions zoned_opt = base_opt;
        zoned_opt.cell_allowed = [this](int gx, int gy) {
            return is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, task_tag_);
        };
        res = plan_path_astar(grid_, snap_start_with(zoned_opt), goal.to_point(), zoned_opt);
    }
    if (!res.found) {
        res = plan_path_astar(grid_, snap_start_with(base_opt), goal.to_point(), base_opt);
        if (!res.found && apply_dock_policy) {
            // 若受极端狭窄地形限制导致禁码头后无解，平滑回退原始栅格防止卡死。
            AStarQueryOptions fb_opt = base_opt;
            fb_opt.forbidden_mask = nullptr;
            fb_opt.min_soft_mask = nullptr;
            res = plan_path_astar(grid_, snap_start_with(fb_opt), goal.to_point(), fb_opt);
        }
    }
    if (!res.found) return {};

    std::vector<TileCoord> out;
    out.reserve(res.waypoints.size());
    for (const auto& wp : res.waypoints) out.push_back(TileCoord{wp.gx, wp.gy});
    return out;
}

bool NavSession::verify_camera_yaw_by_forward_probe(TaskContext& ctx,
                                                    VirtualJoystick& joy,
                                                    bool allow_turn_retry) {
    if (!active_ || camera_yaw_verified_ || !options_.allow_initial_map_open ||
        !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        return false;
    }

    // 1. 仅允许基于可信地图观测锚点（A 锚）起算前探；若 try_attach 已取得有效锚点直接复用避免冗余开图，
    //    否则先强制重定位建立 A 锚。未取得可信 A 锚绝不把临时地图中心当真起点，亦不锁死重试。
    if (!has_map_anchor() || !pose_.has_anchor()) {
        if (!maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true) ||
            !has_map_anchor() || !pose_.has_anchor()) {
            return false;
        }
    }

    const bool locked_360_probe =
        options_.lock_camera_360_steering && joy.is_multitouch() && (meta_.flat_max_zoom || meta_.bpp_used);
    const double probe_move_s = locked_360_probe ? 1.20 : 1.05;
    const double probe_dead_s = locked_360_probe
                                    ? (joy.effective_move_start_dwell_s() + 0.055)
                                    : std::max(0.0, calib_.move_startup_deadtime_s);
    const double expected_probe_dist =
        effective_motion_speed_tiles_s(calib_, 1.0, false) * std::max(0.10, probe_move_s - probe_dead_s);
    const double min_probe_dist = std::max(0.35, 0.55 * expected_probe_dist);

    double active_probe_rel_deg = 0.0;
    auto run_probe_leg = [&](double probe_rel_deg) -> double {
        if (!has_map_anchor() || !pose_.has_anchor() || ctx.should_stop()) return -1.0;
        active_probe_rel_deg = probe_rel_deg;
        const Pose2D anchor_a = pose_.pose();
        Image f0;
        if (auto cap0 = ctx.frames->capture(); cap0.ok() && !cap0.value.empty()) {
            f0 = std::move(cap0.value);
            ensure_joystick_center_calibrated(ctx, joy, f0, meta_);
        }
        if (ctx.should_stop()) return -1.0;
        const double stick_angle = (-kNavPi * 0.5) + probe_rel_deg * kDegToRad;
        const double probe_dwell_s = joy.effective_move_start_dwell_s();
        if (!joy.step_move(stick_angle, 1.0, probe_move_s, /*release_after=*/true) || ctx.should_stop()) {
            return -1.0;
        }
        Image f1;
        if (auto cap1 = ctx.frames->capture(); cap1.ok() && !cap1.value.empty()) {
            f1 = std::move(cap1.value);
        }
        MotionCommand mcmd{probe_move_s, true, false, probe_rel_deg, 1.0, 0.0, true, 0.0, false};
        if (locked_360_probe) {
            mcmd.decoupled_kinematics = true;
            mcmd.move_start_dwell_s = probe_dwell_s;
        }
        // 前探依赖 M 图 A->B 硬锚点验证真实位移与航向，传入空帧避免静态测试帧被 vo_static_tick 抹除 cmd_path_len_。
        const Image probe_empty;
        (void)record_motion(probe_empty, probe_empty, mcmd);
        // 前探短步与遇阻转镜仅用于验证相机航向，不得写入在线步行速度或拉镜标定 EMA。
        reprobe_walk_s_ = 0.0;
        reprobe_slow_walk_s_ = 0.0;
        reprobe_sprint_s_ = 0.0;
        reprobe_cam_drag_dx_ = 0.0;
        reprobe_cam_drag_abs_dx_ = 0.0;
        if (ctx.should_stop()) return -1.0;
        if (!maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true)) {
            return -1.0;
        }
        const Pose2D anchor_b = pose_.pose();
        return std::hypot(anchor_b.x - anchor_a.x, anchor_b.y - anchor_a.y);
    };

    auto turn_camera_by_deg = [&](double delta_deg) {
        const double dpp = std::clamp(
            effective_deg_per_camera_px(ctx.mapper ? ctx.mapper->frame_height() : 0),
            0.08, 0.45);
        const double sign = (delta_deg >= 0.0) ? 1.0 : -1.0;
        double rem_deg = std::abs(delta_deg);
        const int max_turn_steps = std::clamp(
            static_cast<int>(std::ceil(rem_deg / (180.0 * dpp))) + 2, 4, 16);
        for (int i = 0; i < max_turn_steps && rem_deg >= 6.0 && !ctx.should_stop(); ++i) {
            const double step_px = std::clamp(rem_deg / dpp, 10.0, 180.0);
            if (!joy.drag_camera(sign * step_px, 0.0, 8, 0.025, /*resume_move=*/false)) {
                break;
            }
            const double applied = sign * step_px * dpp;
            (void)record_yaw_delta(static_cast<float>(applied));
            rem_deg -= std::abs(applied);
        }
        // 前探遇阻转向清零拉镜像素累计，避免后续 maybe_reprobe 污染 deg_per_camera_px。
        reprobe_cam_drag_dx_ = 0.0;
        reprobe_cam_drag_abs_dx_ = 0.0;
    };

    double moved = run_probe_leg(0.0);
    // 任意摇杆推角 probe_rel_deg 下，角色身体箭头（hit_yaw）对准 camera_yaw + probe_rel_deg；
    // 若平/BPP 图上实际位移反推航向与身体箭头偏差 > 25°，说明发生斜向滑墙，切换方向寻找开阔象限。
    auto leg_slid = [&]() -> bool {
        const double expected_body_yaw = normalize_angle_deg(pose_.pose().yaw_deg + active_probe_rel_deg);
        return (meta_.flat_max_zoom || meta_.bpp_used) && last_reprobe_hit_yaw_known_ &&
               pose_.last_yaw_inferred() &&
               std::abs(angle_diff_deg(expected_body_yaw, last_reprobe_hit_yaw_deg_)) > 25.0;
    };
    auto leg_ok = [&]() -> bool {
        return (moved >= min_probe_dist) && !leg_slid() &&
               (pose_.last_yaw_inferred() || pose_.pose().yaw_known);
    };
    if (leg_slid()) {
        PETIT_DBG_LOG(ctx, "[NAV_PROBE_SLIDE] moved=" + std::to_string(moved) +
                               " inferred=" + std::to_string(pose_.pose().yaw_deg) +
                               " rel=" + std::to_string(active_probe_rel_deg) +
                               " hit_yaw=" + std::to_string(last_reprobe_hit_yaw_deg_));
        if (moved >= min_probe_dist && last_reprobe_hit_yaw_known_) {
            const Pose2D cur = pose_.pose();
            const double body_inferred_cam =
                normalize_angle_deg(last_reprobe_hit_yaw_deg_ - active_probe_rel_deg);
            pose_.reset(cur.x, cur.y, body_inferred_cam, cur.sigma_xy, 10.0, true, true);
            camera_yaw_verified_ = true;
            return true;
        }
    }
    if (allow_turn_retry && moved >= 0.0 && !leg_ok() && !ctx.should_stop()) {
        // 锁镜头 360° 模式下遇阻严禁转镜（保持相机零漂移），直接切换左手摇杆方向 (+90°/180°/-90°) 重试；
        // 旧式全景图或无障碍单指模式保持右转镜头 +90° 重试以保证完全兼容。
        constexpr double kProbeRetryRels[3] = {90.0, 180.0, -90.0};
        double prev_moved = moved;
        for (int turn_try = 0; turn_try < 3 && moved >= 0.0 && !leg_ok() && !ctx.should_stop(); ++turn_try) {
            if (turn_try >= 1 && prev_moved < 1e-3 && moved < 1e-3) {
                break;
            }
            prev_moved = moved;
            if (locked_360_probe) {
                moved = run_probe_leg(kProbeRetryRels[turn_try]);
            } else {
                turn_camera_by_deg(90.0);
                if (ctx.should_stop()) break;
                moved = run_probe_leg(0.0);
            }
            if (leg_slid()) {
                PETIT_DBG_LOG(ctx, "[NAV_PROBE_SLIDE] try=" + std::to_string(turn_try + 1) +
                                       " moved=" + std::to_string(moved) +
                                       " inferred=" + std::to_string(pose_.pose().yaw_deg) +
                                       " rel=" + std::to_string(active_probe_rel_deg) +
                                       " hit_yaw=" + std::to_string(last_reprobe_hit_yaw_deg_));
            }
        }
    }

    if (!leg_ok() && moved >= min_probe_dist) {
        const Pose2D cur = pose_.pose();
        const double fallback_yaw =
            ((meta_.flat_max_zoom || meta_.bpp_used) && last_reprobe_hit_yaw_known_)
                ? normalize_angle_deg(last_reprobe_hit_yaw_deg_ - active_probe_rel_deg)
                : cur.yaw_deg;
        pose_.reset(cur.x, cur.y, fallback_yaw, cur.sigma_xy, 15.0, true, true);
    }

    // 仅在实测取得足够且未发生滑墙截短的 A->B 位移并完成航向验证后才锁死 camera_yaw_verified_。
    const bool verified = leg_ok();
    if (verified) {
        // 实机 cmd 150 三组全岛压测证实：当 A->B 位移已通过无滑墙门控（moved >= min_probe_dist && !leg_slid()）后，
        // 4.5 格短基线位移角易受边缘视差/箭头旋转偏置引入 ±6~7° 误差，而无阻直行 1.2s 后 M 图橙色箭头朝向
        // body_inferred_cam = hit_yaw - probe_rel_deg 对视差与边界停滞完全免疫，实测稳定达到 <0.6° 精度！
        if ((meta_.flat_max_zoom || meta_.bpp_used) && last_reprobe_hit_yaw_known_) {
            const double disp_yaw = pose_.pose().yaw_deg;
            const double body_inferred_cam =
                normalize_angle_deg(last_reprobe_hit_yaw_deg_ - active_probe_rel_deg);
            const double diff_db = angle_diff_deg(body_inferred_cam, disp_yaw);
            // 二者高度一致（|diff| <= 4.5°）时以 65/35 融合以抑制开手机瞬间轻微侧身；
            // 仅当边缘视差/箭头旋转造成位移角偏离 >4.5° 时以视差免疫的身体箭头主导精锁（全实测误差 <0.6°）。
            const double fused_cam_yaw =
                (std::abs(diff_db) <= 4.5)
                    ? normalize_angle_deg(disp_yaw + 0.35 * diff_db)
                    : body_inferred_cam;
            pose_.set_yaw_preserving_inferred(fused_cam_yaw, 1.5);
            PETIT_DBG_LOG(ctx, "[NAV_PROBE_LOCK] disp_yaw=" + std::to_string(disp_yaw) +
                                   " body_cam_yaw=" + std::to_string(body_inferred_cam) +
                                   " fused=" + std::to_string(fused_cam_yaw) +
                                   " rel=" + std::to_string(active_probe_rel_deg) +
                                   " moved=" + std::to_string(moved));
        }
        camera_yaw_verified_ = true;
    }
    return verified;
}

bool NavSession::step_along_path(TaskContext& ctx,
                                 VirtualJoystick& joy,
                                 const Image& prev_frame,
                                 Image& out_cur_frame,
                                 const std::vector<TileCoord>& path,
                                 int max_steps,
                                 std::string_view status,
                                 bool keep_holding,
                                 double deadline_s) {
    if (!active_ || path.empty() || max_steps <= 0 || !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        return false;
    }

    const TileCoord goal = path.back();
    std::size_t wp_idx = 0;
    double best_d2 = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < path.size(); ++i) {
        const double dx = path[i].center_x() - pose_.pose().x;
        const double dy = path[i].center_y() - pose_.pose().y;
        if (dx * dx + dy * dy < best_d2) {
            best_d2 = dx * dx + dy * dy;
            wp_idx = i;
        }
    }
    auto is_narrow_bridge_wp = [&](int gx, int gy) -> bool {
        if (grid_.empty() || grid_.cell_kind(gx, gy) != GridCellKind::Bridge) return false;
        int water_adj = 0;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const int nx = gx + dx;
                const int ny = gy + dy;
                if (!grid_.in_bounds(nx, ny)) continue;
                const GridCellKind k = grid_.cell_kind(nx, ny);
                if (k == GridCellKind::WaterDeep || k == GridCellKind::NarrowRiver) ++water_adj;
            }
        }
        return water_adj >= 2;
    };
    if (wp_idx == 0u && wp_idx + 1u < path.size() &&
        !grid_.requires_jump(path[wp_idx].gx, path[wp_idx].gy) &&
        !is_narrow_bridge_wp(path[wp_idx].gx, path[wp_idx].gy)) {
        ++wp_idx;
    }
    publish_state(status, goal, path, false);

    Image prev_buf;
    const Image empty_img;
    const bool aliased = (&prev_frame == &out_cur_frame);
    bool have_ref_in_prev_buf = false;

    // 首步前极速检查误触发对话/来电/救援/播报弹窗（零阻塞时直接返回无额外耗时），受可选 deadline_s 硬约束。
    {
        const double dlg_budget = (deadline_s > 0.0) ? std::min(12.0, deadline_s - ctx.clock->now_s()) : 12.0;
        if (deadline_s > 0.0 && dlg_budget < 0.5) {
            joy.release_move();
            last_hold_motion_clock_s_ = -1.0;
            return false;
        }
        const ImageView seed_v = prev_frame.empty() ? ImageView{} : prev_frame.view();
        const auto rec = ::petit::recover_from_accidental_dialogue(
            ctx, &joy, dlg_budget, /*relock_pitch_after=*/true, seed_v.empty() ? nullptr : &seed_v);
        if (rec.was_blocked) {
            if (!rec.recovered || ctx.should_stop()) {
                joy.release_all();
                return false;
            }
            stall_.reset();
            if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                prev_buf = std::move(fc.value);
                have_ref_in_prev_buf = true;
            }
        }
    }

    double last_jump_s = -1e9;
    GridEdge last_jump_edge{};
    bool has_last_jump_edge = false;
    auto try_auto_jump_on_prompt = [&](const Image& frame, bool resume_move, bool allow_for_step) -> bool {
        if (!allow_for_step) return false;
        if (frame.empty() || ctx.should_stop()) return false;
        const double now_s = ctx.clock->now_s();
        if ((now_s - last_jump_s) < 0.55) return false;
        if (!::petit::JumpPromptDetector::is_visible(frame.view(), *ctx.mapper)) return false;
        // 画面右下角已真实匹配到跳跃图标：仅在 tap_slot 确认发出输入时更新冷却与停滞计数。
        if (!joy.tap_slot("jump_button", 0.05, resume_move)) return false;
        last_jump_s = ctx.clock->now_s();
        flat_stall_steps_ = 0;
        return true;
    };

    for (int step = 0; step < max_steps && !ctx.should_stop(); ++step) {
        const double step_wall_t0 = ctx.clock->now_s();
        if (deadline_s > 0.0 && step_wall_t0 >= deadline_s) {
            flush_held_motion(ctx, joy, /*release_after=*/true);
            break;
        }
        // 持续按住左摇杆期间，上一步 capture() 之后经历的 VO/ONNX/寻路等外部挂钟耗时都在真实奔走，
        // 立刻先行无损结转入 pose_ 并推进计时起点，杜绝 0.85s 截断漏步或被本拍 vo_static_tick 误清零。
        if (joy.is_multitouch() && joy.is_moving() && last_hold_motion_clock_s_ >= 0.0) {
            if ((step_wall_t0 - last_hold_motion_clock_s_) > 0.015) {
                flush_held_motion(ctx, joy, /*release_after=*/false);
            }
        } else {
            last_hold_motion_clock_s_ = -1.0;
        }

        const Pose2D p = pose_.pose();
        const double eff_arrival_rad =
            grid_.requires_jump(goal.gx, goal.gy) ? kJumpArrivalRadiusTiles : kArrivalRadiusTiles;
        if (std::hypot(goal.center_x() - p.x, goal.center_y() - p.y) <= eff_arrival_rad) {
            flush_held_motion(ctx, joy, /*release_after=*/true);
            publish_state(status, goal, path, false);
            return true;
        }
        auto line_clear_for_wp_skip = [&](double sx, double sy, const TileCoord& dst, bool check_soft_cost = true) -> bool {
            if (grid_.empty()) return true;
            const double dx = dst.center_x() - sx;
            const double dy = dst.center_y() - sy;
            const double dist = std::hypot(dx, dy);
            if (dist < 1e-6) return true;
            const int start_gx = static_cast<int>(std::floor(sx));
            const int start_gy = static_cast<int>(std::floor(sy));
            const bool has_e = grid_.has_elevation();
            std::uint8_t prev_e =
                (has_e && grid_.in_bounds(start_gx, start_gy)) ? grid_.elevation_at(start_gx, start_gy) : 0u;
            const double max_soft =
                std::max(grid_.in_bounds(start_gx, start_gy) ? grid_.data().soft_cost_at(start_gx, start_gy) : 0.0,
                         grid_.in_bounds(dst.gx, dst.gy) ? grid_.data().soft_cost_at(dst.gx, dst.gy) : 0.0) +
                0.05;
            const int steps = std::max(1, static_cast<int>(std::ceil(dist / 0.35)));
            for (int k = 1; k <= steps; ++k) {
                const double t = static_cast<double>(k) / static_cast<double>(steps);
                const int gx = static_cast<int>(std::floor(sx + t * dx));
                const int gy = static_cast<int>(std::floor(sy + t * dy));
                if (gx == start_gx && gy == start_gy) continue;
                if (!grid_.in_bounds(gx, gy) || !grid_.is_walkable(gx, gy)) {
                    return false;
                }
                if (has_e) {
                    const std::uint8_t cur_e = grid_.elevation_at(gx, gy);
                    // 允许平缓坡道相邻单级高程过渡（|Δe|<=1 且非跳跃格），严禁跨越 >=2 级高差断崖！
                    if (std::abs(static_cast<int>(cur_e) - static_cast<int>(prev_e)) > 1) {
                        return false;
                    }
                    prev_e = cur_e;
                }
                if (gx == dst.gx && gy == dst.gy) continue;
                if (grid_.requires_jump(gx, gy)) {
                    return false;
                }
                // 严禁前瞻跳点斜切穿过房屋/树木 2 格硬安全区（终点 2.5 格近区豁免，防树前/门前卡滞）。
                if (grid_.is_hard_avoid(gx, gy) &&
                    std::hypot(static_cast<double>(gx) + 0.5 - goal.center_x(),
                               static_cast<double>(gy) + 0.5 - goal.center_y()) > 2.5) {
                    return false;
                }
                if (check_soft_cost && grid_.total_soft_cost_at(gx, gy) > max_soft) {
                    return false;
                }
            }
            return true;
        };
        while (wp_idx + 1u < path.size()) {
            const TileCoord cur_wp = path[wp_idx];
            const bool is_jump_wp = grid_.requires_jump(cur_wp.gx, cur_wp.gy);
            const bool is_bridge_wp = is_narrow_bridge_wp(cur_wp.gx, cur_wp.gy);
            const double dist_c = std::hypot(cur_wp.center_x() - p.x, cur_wp.center_y() - p.y);
            const double adv_rad = is_jump_wp ? 0.35 : kWaypointAdvanceRadiusTiles;
            bool advance = (dist_c <= adv_rad);
            if (!advance && !is_jump_wp && !is_bridge_wp) {
                const TileCoord nxt_wp = path[wp_idx + 1u];
                // 物理步距单拍约 1.5~2.2 格：已靠近普通航点且直连下一点严守房屋/树木安全余量与软代价上限时才推进，
                // 彻底消除跳点斜切擦房/擦树触发 45° 滑墙。
                if (dist_c <= kWaypointClearAdvanceRadiusTiles &&
                    line_clear_for_wp_skip(p.x, p.y, nxt_wp, /*check_soft_cost=*/true)) {
                    advance = true;
                }
                const double sx = nxt_wp.center_x() - cur_wp.center_x();
                const double sy = nxt_wp.center_y() - cur_wp.center_y();
                const double seg_len2 = sx * sx + sy * sy;
                if (!advance && seg_len2 > 1e-6) {
                    const double proj = (p.x - cur_wp.center_x()) * sx + (p.y - cur_wp.center_y()) * sy;
                    if (proj >= 0.0) {
                        const double t = std::clamp(proj / seg_len2, 0.0, 1.0);
                        const double qx = cur_wp.center_x() + t * sx;
                        const double qy = cur_wp.center_y() + t * sy;
                        if (std::hypot(p.x - qx, p.y - qy) <= 2.5 &&
                            line_clear_for_wp_skip(p.x, p.y, nxt_wp, /*check_soft_cost=*/true)) {
                            advance = true;
                        }
                    }
                }
                if (!advance && wp_idx > 0u && dist_c <= 2.2) {
                    const TileCoord prev_wp = path[wp_idx - 1u];
                    const double vx = cur_wp.center_x() - prev_wp.center_x();
                    const double vy = cur_wp.center_y() - prev_wp.center_y();
                    if (vx * vx + vy * vy > 1e-6 &&
                        (p.x - cur_wp.center_x()) * vx + (p.y - cur_wp.center_y()) * vy >= 0.0 &&
                        line_clear_for_wp_skip(p.x, p.y, nxt_wp, /*check_soft_cost=*/true)) {
                        advance = true;
                    }
                }
            }
            if (!advance) break;
            ++wp_idx;
        }

        const TileCoord next_wp = path[wp_idx];
        const Point start_g{std::clamp(static_cast<int>(std::floor(p.x)), 0, std::max(0, grid_.width() - 1)),
                            std::clamp(static_cast<int>(std::floor(p.y)), 0, std::max(0, grid_.height() - 1))};
        const double desired_yaw =
            normalize_angle_deg(std::atan2(next_wp.center_x() - p.x, -(next_wp.center_y() - p.y)) * kRadToDeg);
        const double yaw_err = angle_diff_deg(desired_yaw, p.yaw_deg);
        if (step == 0) {
            PETIT_DBG_LOG(ctx, "[NAV_STEP] p=(" + std::to_string(p.x) + "," + std::to_string(p.y) +
                                   ") wp=(" + std::to_string(next_wp.gx) + "," + std::to_string(next_wp.gy) +
                                   ") goal=(" + std::to_string(goal.gx) + "," + std::to_string(goal.gy) +
                                   ") yaw=" + std::to_string(p.yaw_deg) +
                                   " des=" + std::to_string(desired_yaw) +
                                   " err=" + std::to_string(yaw_err));
        }
        const double eff_deg_per_px = std::clamp(
            effective_deg_per_camera_px(ctx.mapper ? ctx.mapper->frame_height() : 0),
            0.08, 0.45);
        const double dist_to_wp = std::hypot(next_wp.center_x() - p.x, next_wp.center_y() - p.y);
        const bool was_holding_before_step = joy.is_multitouch() && joy.is_moving();
        bool elev_cliff_jump = false;
        if (grid_.has_elevation() && !(start_g.x == next_wp.gx && start_g.y == next_wp.gy)) {
            const std::uint8_t se = grid_.elevation_at(start_g.x, start_g.y);
            const std::uint8_t de = grid_.elevation_at(next_wp.gx, next_wp.gy);
            (void)elevation_step_extra_cost(se, de, &elev_cliff_jump);
            // 与 PR #1827 JUMP_RULES_VERSION=2（kStepDownFreeM = 0.33m）对齐：
            // 台地间单层 0.60m 上下阶均须走显式跳跃，不再视单层下阶为免跳平走。
            static_assert(kJumpRulesVersion == 2, "Nav V2 expects JUMP_RULES_VERSION == 2");
            if (!elev_cliff_jump && se >= 1u && de >= 1u && se != de) {
                const double dh_m = (static_cast<double>(de) - static_cast<double>(se)) * kLevelM;
                const StepTransitionKind tr = classify_step_transition(dh_m);
                elev_cliff_jump = (tr == StepTransitionKind::JumpUp || tr == StepTransitionKind::JumpDown);
            }
        }
        const bool need_jump = grid_.requires_jump(next_wp.gx, next_wp.gy) || elev_cliff_jump;
        const bool allow_jump_this_step = options_.auto_jump_on_prompt || need_jump;
        const GridEdge cur_step_edge_canon =
            GridEdge{start_g.x, start_g.y, next_wp.gx, next_wp.gy}.canonical();
        const bool same_jump_edge = has_last_jump_edge && (cur_step_edge_canon == last_jump_edge);
        const Image& step_seed_frame = have_ref_in_prev_buf ? prev_buf : (step > 0 ? out_cur_frame : prev_frame);
        ensure_joystick_center_calibrated(ctx, joy, step_seed_frame, meta_);
        const bool seed_jump_icon_visible =
            allow_jump_this_step && !step_seed_frame.empty() &&
            ::petit::JumpPromptDetector::is_visible(step_seed_frame.view(), *ctx.mapper);
        // 严禁在屏幕未亮起真实跳跃图标时按栅格猜想盲按跳跃！仅当画面实际匹配到跳跃图标且不在同边冷却期时才点跳。
        const bool should_tap_jump =
            seed_jump_icon_visible && (!same_jump_edge || (ctx.clock->now_s() - last_jump_s) >= 0.90);
        // 实机 cmd 150 证实：锁镜头 360° 全向摇杆转向相机漂移严格为 0.000°，距离重复性 0.001m，
        // 彻底根除 drag_camera 触控死区/非对称增益/吞帧引发的航向漂移与拐弯停顿。
        const bool use_locked_camera_360 =
            options_.lock_camera_360_steering && joy.is_multitouch() && (meta_.flat_max_zoom || meta_.bpp_used);
        const double step_dwell_s = joy.effective_move_start_dwell_s();
        const double locked_rel_deg = angle_diff_deg(desired_yaw, p.yaw_deg);
        const double locked_pivot_deg =
            was_holding_before_step
                ? std::abs(angle_diff_deg(locked_rel_deg, prev_move_rel_deg_))
                : (has_last_body_yaw_ ? std::abs(angle_diff_deg(desired_yaw, last_body_yaw_deg_)) : 0.0);
        const double startup_pad =
            use_locked_camera_360
                ? ((was_holding_before_step ? 0.0 : (step_dwell_s + 0.055)) +
                   0.079 * std::clamp(locked_pivot_deg / 180.0, 0.0, 1.0))
                : (was_holding_before_step ? 0.0 : calib_.move_startup_deadtime_s);
        // 视线拉直后 dist_to_wp 可达十余格：将单拍检测周期上限收紧至 0.45s（多指仍持续按住不松杆，零启停损耗），
        // 确保每 ~1.3m 复核一次画面/卡滞/滑墙与跳跃提示；若本拍触发新起跳，确保至少推满 0.45s。
        // 接近最终目标点 <=2.2 格时收短步时并在步末收杆，防止继续持杆穿过截帧/ONNX 耗时直接越过目标点折返。
        const bool approaching_final_goal = (wp_idx + 1u == path.size()) && (dist_to_wp <= 2.2);
        const double step_dt = std::clamp(
            dist_to_wp / std::max(0.5, calib_.v_walk) + startup_pad,
            approaching_final_goal ? 0.08 : 0.12, 0.45);
        // 多指模式下遇到真实跳跃图标严禁先松左手摇杆，保持前推并发 contact 2 翻越台子；
        // 单指无障碍模式保持先松摇杆再单指点击跳跃钮的零冲突契约。
        const bool release_after =
            (!joy.is_multitouch() && should_tap_jump) || approaching_final_goal ||
            (!keep_holding && (step + 1 == max_steps));

        double applied_cam_dx = 0.0;
        double actual_move_dt = step_dt;
        double post_yaw = p.yaw_deg;
        double move_rel_deg = 0.0;
        double move_t0 = ctx.clock->now_s();
        const double hold_clock_before_step = last_hold_motion_clock_s_;
        bool fresh_start_this_step = !was_holding_before_step;
        bool did_jump_tap = false;

        // PR #1827 定时台阶跳：仅在 JumpPromptDetector::is_visible 门控与冷却通过且 tap_slot 返回 true 时生效；
        // 点跳后仅继续推杆 kStepPostJumpHoldS (0.20s)，随即抬起左摇杆并静候 kStepLandingSettleS (0.80s)
        // 完成固定 1.228m Root Motion 落地收招，彻底消除旧版固定 0.62s 推杆的落地过冲。
        auto execute_timed_jump_after_tap = [&](double stick_angle, bool release_for_settle) -> bool {
            if (!joy.tap_slot("jump_button", 0.05, /*resume_move=*/true)) {
                return false;
            }
            did_jump_tap = true;
            last_jump_edge = cur_step_edge_canon;
            has_last_jump_edge = true;
            last_jump_s = ctx.clock->now_s();
            flat_stall_steps_ = 0;
            (void)joy.step_move(stick_angle, 1.0, kStepPostJumpHoldS, release_for_settle);
            actual_move_dt = std::max(kStepPostJumpHoldS, ctx.clock->now_s() - move_t0);
            if (release_for_settle && !ctx.should_stop()) {
                sleep_interruptible(ctx, kStepLandingSettleS);
            }
            return true;
        };

        if (use_locked_camera_360) {
            // 锁镜头 360° 全向摇杆驱动：全程零右屏触控（0 次 drag_camera），直接将世界目标方位投影到屏幕摇杆角。
            move_rel_deg = locked_rel_deg;
            const double stick_angle = (-kNavPi * 0.5) + move_rel_deg * kDegToRad;
            move_t0 = ctx.clock->now_s();
            bool timed_jump_done = false;
            if (should_tap_jump && (ctx.clock->now_s() - last_jump_s) >= 0.55) {
                (void)joy.push(stick_angle, 1.0);
                timed_jump_done = execute_timed_jump_after_tap(stick_angle, /*release_for_settle=*/true);
            }
            if (!timed_jump_done) {
                (void)joy.step_move(stick_angle, 1.0, step_dt, release_after);
            }
        } else if (joy.is_multitouch()) {
            // 实抓 cmd 150 证实：未按摇杆起步即并发大转镜或行进中 >45° 大转角易被多点触控吞帧丢角，
            // 而静止 mode=inplace 转镜精度 >93%；故未按杆 >30° 或行进中 >45° 均走静止转镜，行进并发仅作 <=45° 温和修偏。
            const bool need_inplace_turn =
                (std::abs(yaw_err) > 45.0) || (!was_holding_before_step && std::abs(yaw_err) > 30.0);
            if (need_inplace_turn) {
                fresh_start_this_step = true;
                // 偏航角 > 45°：先结算结转步时并短停多段平滑把镜头转正到近正前方（<= 15°），
                // 逐段调用 record_yaw_delta 记账，避免将起步前静止大转角混入 walk_dyaw_deg_。
                flush_held_motion(ctx, joy, /*release_after=*/true);
                Image turn_ref_frame;
                std::uint64_t turn_ref_hash = 0;
                bool check_visual_turn = false;
                if (ctx.frames != nullptr && !ctx.should_stop()) {
                    if (auto pre_cap = ctx.frames->capture(); pre_cap.ok() && !pre_cap.value.empty()) {
                        turn_ref_frame = std::move(pre_cap.value);
                        turn_ref_hash = compute_center_scene_hash(turn_ref_frame.view());
                        if (turn_ref_hash != 0u && turn_ref_hash != frozen_turn_frame_hash_) {
                            frozen_turn_frame_hash_ = 0u;
                            check_visual_turn = frame_has_scene_texture(turn_ref_frame.view());
                        }
                    }
                }
                double cur_yaw = pose_.pose().yaw_deg;
                int swallowed_segs = 0;
                int bit_identical_swallows = 0;
                for (int turn_i = 0; turn_i < 9 && !ctx.should_stop(); ++turn_i) {
                    const double rem_err = angle_diff_deg(desired_yaw, cur_yaw);
                    // 收紧原地大转角退阈至 15°，与 PoseEstimator2D 身体/镜头耦合同阈保持一致，避免转身完立即斜推脱耦。
                    if (std::abs(rem_err) <= 15.0) break;
                    const double seg_dx = std::clamp(rem_err / eff_deg_per_px, -180.0, 180.0);
                    if (std::abs(seg_dx) < 4.0) break;
                    const bool cam_ok = joy.drag_camera(seg_dx, 0.0, 8, 0.025, /*resume_move=*/false);
                    bool seg_swallowed = false;
                    int diff_p50 = 0, diff_p75 = 0;
                    if (cam_ok && check_visual_turn && std::abs(seg_dx) >= 50.0 && !ctx.should_stop()) {
                        if (auto post_cap = ctx.frames->capture(); post_cap.ok() && !post_cap.value.empty()) {
                            if (compute_center_scene_diff(
                                    turn_ref_frame.view(), post_cap.value.view(), diff_p50, diff_p75) &&
                                diff_p50 <= 3 && diff_p75 <= 7) {
                                const std::uint64_t post_hash = compute_center_scene_hash(post_cap.value.view());
                                if (post_hash != 0u && post_hash == turn_ref_hash) {
                                    ++bit_identical_swallows;
                                } else {
                                    bit_identical_swallows = 0;
                                }
                                if (bit_identical_swallows >= 2) {
                                    // 连续两段拖拽返回比特完全一致的静态帧（典型为离线静态帧单测或冻结缓冲）：
                                    // 暂挂视觉吞帧校验直至画面出现新帧自动恢复，避免无意义空等消耗冷却时间。
                                    frozen_turn_frame_hash_ = post_hash;
                                    check_visual_turn = false;
                                } else {
                                    seg_swallowed = true;
                                }
                            } else {
                                bit_identical_swallows = 0;
                                turn_ref_frame = std::move(post_cap.value);
                                turn_ref_hash = compute_center_scene_hash(turn_ref_frame.view());
                            }
                        }
                    }
                    if (cam_ok && !seg_swallowed) {
                        const double applied_deg = seg_dx * eff_deg_per_px;
                        (void)record_yaw_delta(static_cast<float>(applied_deg));
                        cur_yaw = pose_.pose().yaw_deg;
                    }
                    PETIT_DBG_LOG(ctx, "[NAV_TURN] mode=inplace i=" + std::to_string(turn_i) +
                                           " dx=" + std::to_string(seg_dx) +
                                           " ok=" + std::to_string(cam_ok ? 1 : 0) +
                                           " swal=" + std::to_string(seg_swallowed ? 1 : 0) +
                                           " d50=" + std::to_string(diff_p50) +
                                           " d75=" + std::to_string(diff_p75) +
                                           " rem=" + std::to_string(rem_err) +
                                           " yaw=" + std::to_string(cur_yaw));
                    if (!cam_ok) break;
                    if (seg_swallowed) {
                        ++swallowed_segs;
                        if (swallowed_segs >= 4) break;
                        // 关图/弹窗渐隐期静默吞帧：严禁计入假转角，短暂避让后原位重试，杜绝 120° 航向反走！
                        ctx.clock->sleep_s(0.35);
                        if (auto retry_cap = ctx.frames->capture(); retry_cap.ok() && !retry_cap.value.empty()) {
                            turn_ref_frame = std::move(retry_cap.value);
                            turn_ref_hash = compute_center_scene_hash(turn_ref_frame.view());
                            check_visual_turn = frame_has_scene_texture(turn_ref_frame.view());
                        }
                    }
                }
                if (ctx.should_stop()) break;
                pose_.reset_visual_window();
                if (!turn_ref_frame.empty()) {
                    prev_buf = std::move(turn_ref_frame);
                    have_ref_in_prev_buf = true;
                } else if (auto post_turn_cap = ctx.frames->capture(); post_turn_cap.ok() && !post_turn_cap.value.empty()) {
                    prev_buf = std::move(post_turn_cap.value);
                    have_ref_in_prev_buf = true;
                }
                post_yaw = cur_yaw;
                move_rel_deg = angle_diff_deg(desired_yaw, post_yaw);
                const double stick_angle = (-kNavPi * 0.5) + move_rel_deg * kDegToRad;
                move_t0 = ctx.clock->now_s();
                (void)joy.step_move(stick_angle, 1.0, step_dt, release_after);
            } else if (std::abs(yaw_err) > 8.0) {
                // 中小偏航差（行进中 8°..45° / 起步 8°..30°）：保持左手摇杆持续按住不松手，同时并发用 contact 1 柔和追正相机（单步 <=80px 防吞帧）。
                applied_cam_dx = std::clamp(yaw_err * 0.65 / eff_deg_per_px, -80.0, 80.0);
                const double mid_yaw = normalize_angle_deg(p.yaw_deg + 0.5 * applied_cam_dx * eff_deg_per_px);
                post_yaw = normalize_angle_deg(p.yaw_deg + applied_cam_dx * eff_deg_per_px);
                const double mid_stick = (-kNavPi * 0.5) + angle_diff_deg(desired_yaw, mid_yaw) * kDegToRad;
                move_rel_deg = angle_diff_deg(desired_yaw, post_yaw);
                const double post_stick = (-kNavPi * 0.5) + move_rel_deg * kDegToRad;

                move_t0 = ctx.clock->now_s();
                (void)joy.push(mid_stick, 1.0);
                bool timed_jump_done = false;
                if (should_tap_jump && (ctx.clock->now_s() - last_jump_s) >= 0.55) {
                    const bool release_for_settle = need_jump || !keep_holding;
                    timed_jump_done = execute_timed_jump_after_tap(mid_stick, release_for_settle);
                    if (timed_jump_done) {
                        applied_cam_dx = 0.0;
                        post_yaw = p.yaw_deg;
                        move_rel_deg = angle_diff_deg(desired_yaw, post_yaw);
                    }
                }
                if (!timed_jump_done) {
                    const double cam_t0 = ctx.clock->now_s();
                    const bool cam_ok = joy.drag_camera(applied_cam_dx, 0.0, 8, 0.025, /*resume_move=*/true);
                    if (ctx.should_stop()) break;
                    double eff_post_stick = post_stick;
                    if (!cam_ok) {
                        applied_cam_dx = 0.0;
                        post_yaw = p.yaw_deg;
                        move_rel_deg = angle_diff_deg(desired_yaw, post_yaw);
                        eff_post_stick = (-kNavPi * 0.5) + move_rel_deg * kDegToRad;
                    }
                    const double cam_elapsed = std::max(0.0, ctx.clock->now_s() - cam_t0);
                    const double rem_dt = std::max(0.02, step_dt - cam_elapsed);
                    actual_move_dt = cam_elapsed + rem_dt;
                    (void)joy.step_move(eff_post_stick, 1.0, rem_dt, release_after);
                }
            } else {
                move_rel_deg = angle_diff_deg(desired_yaw, p.yaw_deg);
                const double stick_angle = (-kNavPi * 0.5) + move_rel_deg * kDegToRad;
                move_t0 = ctx.clock->now_s();
                bool timed_jump_done = false;
                if (should_tap_jump && (ctx.clock->now_s() - last_jump_s) >= 0.55) {
                    const bool release_for_settle = need_jump || !keep_holding;
                    (void)joy.push(stick_angle, 1.0);
                    timed_jump_done = execute_timed_jump_after_tap(stick_angle, release_for_settle);
                }
                if (!timed_jump_done) {
                    (void)joy.step_move(stick_angle, 1.0, step_dt, release_after);
                }
            }
        } else {
            // 单指 Accessibility 模式：死区收为 26° 优先靠斜推 move_rel_deg 微调，减少停步切指。
            const bool turn_cam = std::abs(yaw_err) > 26.0;
            applied_cam_dx = turn_cam ? std::clamp(yaw_err / eff_deg_per_px, -95.0, 95.0) : 0.0;
            if (turn_cam) {
                const bool cam_ok = joy.drag_camera(applied_cam_dx, 0.0, 6, 0.025, false);
                if (ctx.should_stop()) break;
                if (!cam_ok) {
                    applied_cam_dx = 0.0;
                }
            }
            post_yaw = normalize_angle_deg(p.yaw_deg + applied_cam_dx * eff_deg_per_px);
            move_rel_deg = angle_diff_deg(desired_yaw, post_yaw);
            const double stick_angle = (-kNavPi * 0.5) + move_rel_deg * kDegToRad;
            move_t0 = ctx.clock->now_s();
            (void)joy.step_move(stick_angle, 1.0, step_dt, release_after);
        }

        if (should_tap_jump && !did_jump_tap && !ctx.should_stop() &&
            (ctx.clock->now_s() - last_jump_s) >= 0.55) {
            const bool keep_push_during_jump = joy.is_multitouch() && !release_after;
            if (joy.tap_slot("jump_button", 0.05, keep_push_during_jump)) {
                did_jump_tap = true;
                last_jump_edge = cur_step_edge_canon;
                has_last_jump_edge = true;
                last_jump_s = ctx.clock->now_s();
                flat_stall_steps_ = 0;
                if (keep_push_during_jump && !ctx.should_stop()) {
                    const bool release_for_settle = use_locked_camera_360 || need_jump || !keep_holding;
                    ctx.clock->sleep_s(kStepPostJumpHoldS);
                    actual_move_dt += kStepPostJumpHoldS;
                    if (release_for_settle) {
                        joy.release_move(TouchReleaseReason::NormalHold);
                        if (!ctx.should_stop()) {
                            sleep_interruptible(ctx, kStepLandingSettleS);
                        }
                    }
                } else if (!ctx.should_stop()) {
                    sleep_interruptible(ctx, kStepLandingSettleS);
                }
            }
        }
        if (ctx.should_stop()) break;

        last_status_.assign(status.data(), status.size());
        last_goal_ = goal;
        if (&path != &last_path_) last_path_ = path;

        const bool still_holding = joy.is_multitouch() && !release_after && joy.is_moving();
        auto cur_cap = ctx.frames->capture();
        const double post_cap_s = ctx.clock->now_s();
        double accounted_dt = actual_move_dt;
        if (still_holding) {
            // 持续按住左摇杆期间直接以单调墙钟无缝积分（衔接上拍计时起点），杜绝 step 间零散缝隙漏步。
            const double span_t0 =
                (!fresh_start_this_step && hold_clock_before_step >= 0.0) ? hold_clock_before_step : move_t0;
            const double wall_dt = std::max(actual_move_dt, post_cap_s - span_t0);
            accounted_dt = std::clamp(wall_dt, actual_move_dt, 2.5);
            last_hold_motion_clock_s_ = post_cap_s;
        } else {
            last_hold_motion_clock_s_ = -1.0;
        }
        const double pivot_deg =
            use_locked_camera_360
                ? locked_pivot_deg
                : (prev_step_holding_ ? std::abs(angle_diff_deg(move_rel_deg, prev_move_rel_deg_)) : 0.0);
        // 仅在画面真实出现跳跃图标并实际触发新起跳且 accounted_dt >= 0.60s 时才施加悬崖动作锁扣除。
        const bool cliff_transition_for_cmd = did_jump_tap && (accounted_dt >= 0.60);
        MotionCommand mcmd{accounted_dt, true, false, move_rel_deg, 1.0, applied_cam_dx,
                           fresh_start_this_step, pivot_deg, cliff_transition_for_cmd};
        if (use_locked_camera_360) {
            mcmd.decoupled_kinematics = true;
            mcmd.move_start_dwell_s = fresh_start_this_step ? step_dwell_s : 0.0;
        }
        prev_step_holding_ = still_holding;
        prev_move_rel_deg_ = move_rel_deg;
        last_body_yaw_deg_ = normalize_angle_deg(post_yaw + move_rel_deg);
        has_last_body_yaw_ = true;

        const double pre_rec_x_all = pose_.pose().x;
        const double pre_rec_y_all = pose_.pose().y;
        double rec_step_d = 0.0;
        if (cur_cap.ok() && !cur_cap.value.empty()) {
            const bool use_prev_buf = have_ref_in_prev_buf || step > 0 || aliased;
            if (!have_ref_in_prev_buf && (step > 0 || aliased)) {
                prev_buf = std::move(out_cur_frame);
            }
            out_cur_frame = std::move(cur_cap.value);
            const double pre_rec_yaw = pose_.pose().yaw_deg;
            (void)record_motion(use_prev_buf ? prev_buf : prev_frame, out_cur_frame, mcmd);
            rec_step_d = std::hypot(pose_.pose().x - pre_rec_x_all, pose_.pose().y - pre_rec_y_all);
            const double d_rec_yaw = angle_diff_deg(pose_.pose().yaw_deg, pre_rec_yaw);
            if (std::abs(d_rec_yaw - applied_cam_dx * eff_deg_per_px) >= 5.0) {
                PETIT_DBG_LOG(ctx, "[NAV_VO_YAW] step=" + std::to_string(step) +
                                       " pre=" + std::to_string(pre_rec_yaw) +
                                       " post=" + std::to_string(pose_.pose().yaw_deg) +
                                       " cam_dx=" + std::to_string(applied_cam_dx));
            }
            have_ref_in_prev_buf = false;
            // 仅当本拍尚未起跳且实时画面真实匹配到右下角跳跃图标（且开启自动跳或当前边需跳）时，才并发按跳翻越！
            if (!did_jump_tap &&
                try_auto_jump_on_prompt(out_cur_frame, !release_after, allow_jump_this_step) &&
                joy.is_multitouch() && !release_after && !ctx.should_stop()) {
                ctx.clock->sleep_s(kStepPostJumpHoldS);
            }
        } else {
            (void)record_motion(empty_img, empty_img, mcmd);
            rec_step_d = std::hypot(pose_.pose().x - pre_rec_x_all, pose_.pose().y - pre_rec_y_all);
        }

        // 卡滞时优先排查是否误触 NPC 对话/弹窗，避免误计跳跃失败或原地顶墙（同样受可选 deadline_s 硬约束）。
        if (stall_.is_stalled() && !out_cur_frame.empty()) {
            const double dlg_budget = (deadline_s > 0.0) ? std::min(12.0, deadline_s - ctx.clock->now_s()) : 12.0;
            if (deadline_s > 0.0 && dlg_budget < 0.5) {
                joy.release_move();
                last_hold_motion_clock_s_ = -1.0;
                break;
            }
            const ImageView cur_v = out_cur_frame.view();
            const auto rec = ::petit::recover_from_accidental_dialogue(
                ctx, &joy, dlg_budget, /*relock_pitch_after=*/true, &cur_v);
            if (rec.was_blocked) {
                if (!rec.recovered || ctx.should_stop()) {
                    joy.release_all();
                    return false;
                }
                stall_.reset();
                if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                    out_cur_frame = std::move(fc.value);
                }
                continue;
            }
        }

        const bool has_step_edge = !(start_g.x == next_wp.gx && start_g.y == next_wp.gy);
        const GridEdge jedge{start_g.x, start_g.y, next_wp.gx, next_wp.gy};
        // 若 next_wp 距离 start_g 超过 1 格，同时定位朝向 next_wp 的单步相邻边，确保封边直接命中 A* 邻接转移。
        const int adj_dx = (next_wp.gx > start_g.x) ? 1 : ((next_wp.gx < start_g.x) ? -1 : 0);
        const int adj_dy = (next_wp.gy > start_g.y) ? 1 : ((next_wp.gy < start_g.y) ? -1 : 0);
        const GridEdge adj_edge{start_g.x, start_g.y, start_g.x + adj_dx, start_g.y + adj_dy};
        const bool extra_adj_edge =
            has_step_edge && (adj_edge.canonical() != jedge.canonical()) &&
            grid_.in_bounds(adj_edge.x1, adj_edge.y1);

        if (need_jump) {
            if (stall_.is_stalled()) {
                ++consecutive_jump_fails_;
                const bool edge_blk = has_step_edge && grid_.record_jump_failure(jedge);
                const bool adj_blk = extra_adj_edge && grid_.record_jump_failure(adj_edge);
                const bool cell_blk = record_jump_fail_at_cell(next_wp.gx, next_wp.gy);
                stall_.reset();
                if (edge_blk || adj_blk || cell_blk) {
                    joy.release_all();
                    return false;
                }
            } else if (stall_.stuck_count() == 0 && !stall_.last_sample_was_zero_motion() &&
                       rec_step_d >= 0.15) {
                // 仅在真正迈出位移且无零位移告警时清零失败计数；否则 stall_.reset() 后的下一拍会立刻
                // 把 cnt=1 清回 0，导致 kJumpFailBlacklistThreshold=2 永不可达。
                consecutive_jump_fails_ = 0;
                if (has_step_edge) grid_.record_jump_success(jedge);
                if (extra_adj_edge) grid_.record_jump_success(adj_edge);
                reset_jump_fail_at_cell(next_wp.gx, next_wp.gy);
            }
        } else if (has_step_edge) {
            const GridEdge canon_edge = jedge.canonical();
            if (canon_edge != flat_stall_edge_) {
                flat_stall_edge_ = canon_edge;
                flat_stall_steps_ = 0;
            }
            if (stall_.last_sample_was_zero_motion()) {
                ++flat_stall_steps_;
            } else if (stall_.stuck_count() == 0) {
                flat_stall_steps_ = 0;
                grid_.record_jump_success(jedge);
                if (extra_adj_edge) grid_.record_jump_success(adj_edge);
            }
            // 每条平地边必须独立积累满一轮完整的卡滞帧数（>= trigger_frames），才算该边真实受阻：
            // - 首撞墙边在 stall_.is_stalled() 首次触发当拍即满足 flat_stall_steps_ >= trigger_frames（零延迟 1 次即封边绕路）；
            // - 切入新绕行边时 flat_stall_steps_ 清零，杜绝沿用旧边的 is_stalled()==true 误把新方向一拍封死。
            const int min_edge_stall_steps = std::max(2, stall_.trigger_frames());
            if (stall_.is_stalled() && stall_.last_sample_was_zero_motion() &&
                flat_stall_steps_ >= min_edge_stall_steps) {
                // 平地行进碰河/碰屋檐/未映射障碍：
                // - 画面无跳跃按钮时，一次卡死立即封禁该平地边并触发绕路，同时累计障碍自学习（2 次确认后永久写入 user_overrides.json）；
                // - 画面有跳跃按钮时，沿用 2 次封边门槛给自动跳跃留出机会；
                // - 低纹理雪地/失配帧 last_sample_was_zero_motion() == false 绝不误记。
                const bool jump_prompt_visible =
                    !out_cur_frame.empty() && ctx.mapper != nullptr &&
                    ::petit::JumpPromptDetector::is_visible(out_cur_frame.view(), *ctx.mapper);
                if (!jump_prompt_visible) {
                    // 几何防自困守卫：统计当前格 start_g 仍可通行的 8 邻域出边与已封出边数。
                    // 严禁封死当前格最后 1 条出边（避免静止卡顿把角色困入 1×1 孤格导致后续 plan_path_to 全空），
                    // 且同格已连续封禁 >=4 条方向边说明处于原地卡顿/掉帧而非局部墙体，不再写入永久障碍覆写。
                    constexpr int kDx8Guard[8] = {1, -1, 0, 0, 1, 1, -1, -1};
                    constexpr int kDy8Guard[8] = {0, 0, 1, -1, 1, -1, 1, -1};
                    int open_exits = 0;
                    int blocked_exits = 0;
                    for (int d = 0; d < 8; ++d) {
                        const int nx = start_g.x + kDx8Guard[d];
                        const int ny = start_g.y + kDy8Guard[d];
                        if (!grid_.in_bounds(nx, ny)) continue;
                        if (grid_.is_edge_blacklisted(GridEdge{start_g.x, start_g.y, nx, ny})) {
                            ++blocked_exits;
                        } else if (std::isfinite(grid_.edge_cost(start_g.x, start_g.y, nx, ny))) {
                            ++open_exits;
                        }
                    }
                    if (open_exits > 1) {
                        (void)grid_.blacklist_edge(jedge);
                        if (extra_adj_edge) {
                            (void)grid_.blacklist_edge(adj_edge);
                        }
                        if (blocked_exits < 4) {
                            const int obs_gx = extra_adj_edge ? adj_edge.x1 : next_wp.gx;
                            const int obs_gy = extra_adj_edge ? adj_edge.y1 : next_wp.gy;
                            (void)learn_flat_obstacle_cell(ctx, obs_gx, obs_gy);
                        }
                    }
                    flat_stall_steps_ = 0;
                    joy.release_all();
                    return false;
                }
                const bool edge_blk = grid_.record_jump_failure(jedge);
                const bool adj_blk = extra_adj_edge && grid_.record_jump_failure(adj_edge);
                if ((edge_blk || adj_blk) && flat_stall_steps_ >= min_edge_stall_steps + 1) {
                    flat_stall_steps_ = 0;
                    joy.release_all();
                    return false;
                }
            }
        }

        const Pose2D after_p = pose_.pose();
        if (dist_point_to_segment(goal.center_x(), goal.center_y(),
                                  pre_rec_x_all, pre_rec_y_all, after_p.x, after_p.y) <= eff_arrival_rad) {
            flush_held_motion(ctx, joy, /*release_after=*/true);
            publish_state(status, goal, path, false);
            return true;
        }
    }

    if (ctx.should_stop()) {
        joy.release_all();
    } else if (!keep_holding) {
        joy.release_move();
    }
    return false;
}

std::string_view NavSession::effective_task_tag(std::string_view task_tag) const noexcept {
    return task_tag.empty() ? std::string_view(task_tag_) : task_tag;
}

int NavSession::count_active_zones(std::string_view task_tag) const noexcept {
    int count = 0;
    if (overrides_.zone_mode != "ignore") {
        for (const auto& z : overrides_.include_zones) {
            if (z.matches_task(task_tag)) ++count;
        }
    }
    for (const auto& z : overrides_.exclude_zones) {
        if (z.matches_task(task_tag)) ++count;
    }
    return count;
}

double NavSession::current_time_s(const IClock* clock_override) const noexcept {
    if (clock_override != nullptr) return clock_override->now_s();
    return (clock_ != nullptr) ? clock_->now_s() : monotonic_now_s();
}

std::optional<TileCoord> NavSession::find_center_walkable_tile() const {
    if (grid_.empty()) return std::nullopt;
    return scan_nearest_tile(grid_, grid_.width() * 0.5, grid_.height() * 0.5, [&](int gx, int gy, bool& pref) {
        if (!grid_.is_walkable(gx, gy)) return false;
        pref = (grid_.cell_kind(gx, gy) == GridCellKind::Walkable);
        return true;
    });
}

WeightedTraversableGrid NavSession::build_planning_grid(bool allow_cliff_jump, bool mask_disallowed_zones) const {
    WeightedTraversableGrid copy = grid_;
    for (int gy = 0; gy < copy.height(); ++gy) {
        for (int gx = 0; gx < copy.width(); ++gx) {
            if (!copy.is_walkable(gx, gy)) continue;
            if ((!allow_cliff_jump && copy.requires_jump(gx, gy)) ||
                (mask_disallowed_zones &&
                 !is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, task_tag_))) {
                copy.set_cell_kind(gx, gy, GridCellKind::Blocked);
            }
        }
    }
    return copy;
}

} // namespace petit::nav
