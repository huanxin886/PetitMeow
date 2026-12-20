#include "petit/nav/nav_session.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <limits>
#include <set>
#include <utility>

#include "petit/exploration_vision.hpp"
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
constexpr double kWaypointAdvanceRadiusTiles = 0.65;
constexpr double kUnanchoredSigmaXy = 2.5;
constexpr double kUnanchoredSigmaYawDeg = 25.0;
constexpr double kFallbackDegPerCamPx = 0.25;
constexpr int kDx8[8] = {1, -1, 0, 0, 1, 1, -1, -1};
constexpr int kDy8[8] = {0, 0, 1, -1, 1, -1, 1, -1};
// RAII 地图浮层守卫：只要 open_mobile_map 成功，任何早退路径离开作用域前都必点右上角 X 关闭。
class MapOverlayGuard {
public:
    explicit MapOverlayGuard(TaskContext& ctx) noexcept : ctx_(&ctx) {}
    ~MapOverlayGuard() noexcept { close(); }
    MapOverlayGuard(const MapOverlayGuard&) = delete;
    MapOverlayGuard& operator=(const MapOverlayGuard&) = delete;

    void close() noexcept {
        if (ctx_ != nullptr) {
            (void)close_mobile_map(*ctx_);
            ctx_ = nullptr;
        }
    }

private:
    TaskContext* ctx_ = nullptr;
};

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

std::pair<bool, bool> check_adj_kind(const WeightedTraversableGrid& grid, int gx, int gy, GridCellKind target) {
    bool adj8 = false;
    for (int d = 0; d < 8; ++d) {
        const int nx = gx + kDx8[d];
        const int ny = gy + kDy8[d];
        if (grid.in_bounds(nx, ny) && grid.cell_kind(nx, ny) == target) {
            if (d < 4) return {true, true};
            adj8 = true;
        }
    }
    return {adj8, false};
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
                                           bool& out_opened) {
    out_opened = false;
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) return std::nullopt;
    if (!open_mobile_map(ctx)) return std::nullopt;
    MapOverlayGuard close_guard(ctx);
    ++io_map_open_count;
    out_opened = true;
    const bool zoom_ok = use_max_zoom
                             ? ensure_max_map_zoom(ctx)
                             : ensure_min_map_zoom(ctx, opt.assume_min_zoom, opt.manual_zoom_grace_s);
    if (!zoom_ok || ctx.should_stop()) {
        return std::nullopt;
    }
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) return std::nullopt;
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
        if (opt.allow_initial_map_open) {
            if (auto frame = open_zoom_capture_map(ctx, opt, use_max_zoom, map_open_count_, opened_initial_map);
                frame.has_value()) {
                const auto loc = locate_player_adaptive(frame->view(), make_name_ocr_cb(ctx), make_full_ocr_cb(ctx),
                                                        calib.self_player_name, {}, calib.arrow_foot_offset_px);
                if (loc.found) init_arrow = loc.player;
                init_map_frame = std::move(*frame);
            }
            if (ctx.should_stop()) return false;
        }
    } else {
        if (!opt.allow_initial_map_open) return false;
        auto map_frame = open_zoom_capture_map(ctx, opt, use_max_zoom, map_open_count_, opened_initial_map);
        if (!map_frame.has_value()) return false;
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
        const auto loc = locate_player_adaptive(map_frame->view(), make_name_ocr_cb(ctx), make_full_ocr_cb(ctx),
                                                calib.self_player_name, planet_name, calib.arrow_foot_offset_px);
        if (loc.found) init_arrow = loc.player;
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
        if (auto rp = reprobe_player_on_map(ctx, meta_, center_guess, calib_,
                                            opt.assume_min_zoom, opt.manual_zoom_grace_s,
                                            &reprobe_opened, pano_bgr_.view());
            rp.has_value()) {
            rp->matched_name.clear();
            init_arrow = std::move(rp);
        }
        if (reprobe_opened) {
            ++map_open_count_;
            last_reprobe_s_ = current_time_s(ctx.clock);
        }
    }
    if (init_arrow.has_value()) {
        const Vec2d p = meta_.px_to_tile(init_arrow->foot_px.x, init_arrow->foot_px.y);
        pose_.reset(p.x, p.y, init_arrow->yaw_deg, 0.15,
                    init_arrow->yaw_known ? 3.0 : 35.0, init_arrow->yaw_known, /*has_anchor=*/true);
        reset_reprobe_calib_window(p.x, p.y, init_arrow->yaw_deg, init_arrow->yaw_known, true);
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
    return true;
}

Pose2D NavSession::record_motion(const Image& prev_frame, const Image& cur_frame, const MotionCommand& cmd) {
    if (!active_) return pose_.pose();
    VoObservation vo_obs{};
    const bool has_frames = !prev_frame.empty() && !cur_frame.empty();
    if (has_frames) vo_obs = vo_.estimate(prev_frame.view(), cur_frame.view());
    if (!cur_frame.empty()) ++frame_counter_;
    const VoObservation* vo_ptr = has_frames ? &vo_obs : nullptr;
    const double prev_yaw = pose_.pose().yaw_deg;
    const bool zero_dpp = (std::abs(calib_.deg_per_camera_px) <= 1e-6);
    const double eff_dpp = zero_dpp ? kFallbackDegPerCamPx : calib_.deg_per_camera_px;
    Pose2D updated{};
    if (cmd.camera_dx_px != 0.0 && zero_dpp) {
        CalibrationData eff = calib_;
        eff.deg_per_camera_px = kFallbackDegPerCamPx;
        updated = pose_.predict_and_fuse(cmd, vo_ptr, eff);
    } else {
        updated = pose_.predict_and_fuse(cmd, vo_ptr, calib_);
    }
    const bool stalled_now = stall_.update(cmd.moving, vo_obs);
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
    const bool vo_static_tick = has_frames && vo_obs.valid && !vo_obs.match_failed &&
                                vo_obs.texture_score >= 0.15 &&
                                std::hypot(vo_obs.dx_px, vo_obs.dy_px) < 1.2;
    if (cmd.moving && dt > 0.0 && mag > 0.05 && !stalled_now && !vo_static_tick) {
        const double eff_speed = effective_motion_speed_tiles_s(calib_, mag, cmd.sprinting);
        const double post_yaw = normalize_angle_deg(prev_yaw + cam_dx * eff_dpp);
        const double rel_deg = std::isfinite(cmd.move_rel_deg) ? cmd.move_rel_deg : 0.0;
        const double move_rad = (post_yaw + rel_deg) * kDegToRad;
        const double step_kin = eff_speed * dt;
        reprobe_pred_dx_tiles_ += step_kin * std::sin(move_rad);
        reprobe_pred_dy_tiles_ += -step_kin * std::cos(move_rad);
        reprobe_pred_dist_tiles_ += step_kin;
        if (cmd.sprinting) {
            reprobe_sprint_s_ += dt * mag;
        } else if (mag >= 0.85) {
            // 仅满推步行段计入 v_walk 在线标定时长；半推慢走单独记账防止非线性慢走速度污染 calib_.v_walk。
            const double v_walk = (std::isfinite(calib_.v_walk) && calib_.v_walk > 1e-6) ? calib_.v_walk : 0.0;
            reprobe_walk_s_ += (v_walk > 0.0) ? ((eff_speed / v_walk) * dt) : (dt * mag);
        } else {
            reprobe_slow_walk_s_ += dt;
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

bool NavSession::maybe_reprobe(TaskContext& ctx, bool stalled, bool target_missing, bool force) {
    if (!active_ || ctx.should_stop()) return false;
    const double now_s = current_time_s(ctx.clock);
    if (!force && options_.min_reprobe_interval_s > 0.0 &&
        (now_s - last_reprobe_s_) + 1e-9 < options_.min_reprobe_interval_s) {
        return false;
    }
    const ReprobeSignals sig{pose_.pose().sigma_xy, events_since_reprobe_, consecutive_jump_fails_,
                             stalled || stall_.is_stalled(), target_missing};
    if (!force && !reprobe_policy_.should_reprobe(sig)) return false;

    bool opened = false;
    auto hit = reprobe_player_on_map(ctx, meta_, pose_.pose(), calib_,
                                     options_.assume_min_zoom, options_.manual_zoom_grace_s,
                                     &opened, pano_bgr_.view());
    if (!opened) return false;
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
        const Vec2d real_t = meta_.px_to_tile(hit->foot_px.x, hit->foot_px.y);
        const bool had_stall = reprobe_had_stall_ || stalled || stall_.is_stalled();

        // 先执行硬闭环与位移反推，获得解耦身体箭头后的真实相机航向 pose_.pose().yaw_deg，
        // 随后结合 pose_.last_yaw_inferred() 做在线速度与 deg_per_camera_px 校准。
        pose_.apply_map_anchor(real_t.x, real_t.y, hit->yaw_deg, 0.15,
                               hit->yaw_known ? 3.0 : 35.0, hit->yaw_known);
        const double eff_new_yaw = pose_.pose().yaw_deg;
        const bool eff_new_yaw_known =
            pose_.last_yaw_inferred() || (!pose_.last_yaw_locked() && hit->yaw_known && pose_.pose().yaw_known);

        if (reprobe_has_anchor_ && identity_ok_for_calib) {
            const double dist_actual = std::hypot(real_t.x - reprobe_anchor_x_, real_t.y - reprobe_anchor_y_);
            metric_actual_dist = dist_actual;
            const double pred_dist = reprobe_pred_dist_tiles_;
            const double pred_net = std::hypot(reprobe_pred_dx_tiles_, reprobe_pred_dy_tiles_);
            const double ratio_actual_pred = dist_actual / std::max(0.1, pred_dist);
            metric_speed_ratio = (pred_dist >= 0.1) ? (dist_actual / pred_dist) : 1.0;

            // 严控在线反推入池条件：无卡阻/绕障、纯步行（未混入冲刺）、有效直行（排除 L 形/折返），
            // 实测与预测位移比落在 [0.28, 3.0] 合法区间内再执行限幅 EMA 更新。
            const bool straight_path =
                (pred_dist >= 0.1) && ((pred_net / std::max(1e-6, pred_dist)) >= 0.85);
            const bool valid_walk_sample =
                !had_stall &&
                reprobe_sprint_s_ <= 0.05 &&
                reprobe_slow_walk_s_ <= 0.05 &&
                dist_actual >= 1.0 &&
                reprobe_walk_s_ >= 0.45 &&
                straight_path &&
                ratio_actual_pred >= 0.28 && ratio_actual_pred <= 3.0;

            double expected_dyaw = 0.0;
            double measured_dyaw = 0.0;
            bool yaw_sample_valid = false;
            if (reprobe_anchor_yaw_known_ && eff_new_yaw_known &&
                std::abs(reprobe_cam_drag_dx_) >= 60.0 &&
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
                // 保持 expected/measured 比例精确等于 obs_v_walk / calib_.v_walk，并满足 ema_update_calibration 入口下限。
                const double expected_walk_dist = std::max(2.0, calib_.v_walk * reprobe_walk_s_);
                const double measured_walk_dist = expected_walk_dist * (obs_v_walk / std::max(0.5, calib_.v_walk));

                ema_update_calibration(calib_,
                                       expected_walk_dist,
                                       measured_walk_dist,
                                       expected_dyaw,
                                       measured_dyaw,
                                       /*alpha=*/0.25,
                                       /*sprinting=*/false);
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
        ctx.emit_log("@@PETIT:METRIC@@ " + o.dump());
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
        const auto [adj8, adj4] = check_adj_kind(grid_, gx, gy, GridCellKind::Building);
        if (!adj8 || !is_point_allowed(static_cast<float>(gx) + 0.5f, static_cast<float>(gy) + 0.5f, task_tag_)) {
            return false;
        }
        pref = adj4;
        return true;
    });
}

std::vector<TileCoord> NavSession::plan_path_to(TileCoord goal, bool allow_cliff_jump) const {
    if (!active_ || grid_.empty() || !grid_.in_bounds(goal.gx, goal.gy) || !grid_.is_walkable(goal.gx, goal.gy)) {
        return {};
    }
    if (!allow_cliff_jump && grid_.requires_jump(goal.gx, goal.gy)) return {};

    Point start{
        std::clamp(static_cast<int>(std::floor(pose_.pose().x)), 0, grid_.width() - 1),
        std::clamp(static_cast<int>(std::floor(pose_.pose().y)), 0, grid_.height() - 1),
    };
    // 玩家站在建筑檐角、桌子边、树干边等被标为不可通行的栅格内时，自动吸附至最近可通行格起步，
    // 避免 A* 直接返回空路径把缓存岛图导航整段踢出掉回盲搜兜底！
    if (!grid_.is_walkable(start.x, start.y) || (!allow_cliff_jump && grid_.requires_jump(start.x, start.y))) {
        if (const auto snapped = grid_.nearest_walkable_cell(start.x, start.y, 8, !allow_cliff_jump);
            snapped.has_value()) {
            start = *snapped;
        }
    }
    AStarResult res{};
    if (has_zone_constraints(task_tag_) &&
        is_point_allowed(static_cast<float>(goal.center_x()), static_cast<float>(goal.center_y()), task_tag_)) {
        res = plan_path_astar(build_planning_grid(allow_cliff_jump, true), start, goal.to_point(), true);
    }
    if (!res.found) {
        res = allow_cliff_jump
                  ? plan_path_astar(grid_, start, goal.to_point(), true)
                  : plan_path_astar(build_planning_grid(false, false), start, goal.to_point(), true);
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

    auto run_probe_leg = [&]() -> double {
        if (!has_map_anchor() || !pose_.has_anchor() || ctx.should_stop()) return -1.0;
        const Pose2D anchor_a = pose_.pose();
        Image f0;
        if (auto cap0 = ctx.frames->capture(); cap0.ok() && !cap0.value.empty()) {
            f0 = std::move(cap0.value);
        }
        if (ctx.should_stop()) return -1.0;
        // 纯前推摇杆 0.65s：身体与相机严格同向；移动指令失败则直接放弃本段，不伪造位移。
        if (!joy.step_move(-kNavPi * 0.5, 1.0, 0.65, /*release_after=*/true) || ctx.should_stop()) {
            return -1.0;
        }
        Image f1;
        if (auto cap1 = ctx.frames->capture(); cap1.ok() && !cap1.value.empty()) {
            f1 = std::move(cap1.value);
        }
        const MotionCommand mcmd{0.65, true, false, 0.0, 1.0, 0.0};
        (void)record_motion(f0, f1, mcmd);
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

    double moved = run_probe_leg();
    if (allow_turn_retry && moved >= 0.0 && moved < 0.35 && !ctx.should_stop()) {
        // 正前方遇屋檐/障碍导致位移不足：按当前灵敏度动态计算分段上限，确保 0.08°/px 低灵敏度也能完整右转 +90°。
        const double dpp = std::clamp(
            effective_deg_per_camera_px(ctx.mapper ? ctx.mapper->frame_height() : 0),
            0.08, 0.45);
        double rem_deg = 90.0;
        const int max_turn_steps = std::clamp(
            static_cast<int>(std::ceil(rem_deg / (180.0 * dpp))) + 2, 4, 12);
        for (int i = 0; i < max_turn_steps && rem_deg >= 6.0 && !ctx.should_stop(); ++i) {
            const double step_px = std::clamp(rem_deg / dpp, 10.0, 180.0);
            if (!joy.drag_camera(step_px, 0.0, 8, 0.025, /*resume_move=*/false)) {
                break;
            }
            const double applied = step_px * dpp;
            (void)record_yaw_delta(static_cast<float>(applied));
            rem_deg -= applied;
            if (rem_deg >= 6.0 && !ctx.should_stop()) ctx.clock->sleep_s(0.12);
        }
        // 遇阻右转 +90° 属于前探转向，清零拉镜像素累计避免后续 maybe_reprobe 污染 deg_per_camera_px。
        reprobe_cam_drag_dx_ = 0.0;
        reprobe_cam_drag_abs_dx_ = 0.0;
        if (!ctx.should_stop()) {
            moved = run_probe_leg();
        }
    }

    // 仅在实测取得可信 A->B 位移并完成航向验证后才锁死 camera_yaw_verified_，失败时允许后续重试。
    const bool verified = (moved >= 0.35) && (pose_.last_yaw_inferred() || pose_.pose().yaw_known);
    if (verified) {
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
    if (wp_idx + 1u < path.size()) ++wp_idx;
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
    auto try_auto_jump_on_prompt = [&](const Image& frame, bool resume_move) -> bool {
        if (!options_.auto_jump_on_prompt) return false;
        if (frame.empty() || ctx.should_stop()) return false;
        const double now_s = ctx.clock->now_s();
        if ((now_s - last_jump_s) < 0.55) return false;
        if (!::petit::JumpPromptDetector::is_visible(frame.view(), *ctx.mapper)) return false;
        // 画面右下角已亮出黄色跳跃圆钮：多指模式用 contact 2 并发按跳（不断左摇杆），单指模式安全切指点击。
        (void)joy.tap_slot("jump_button", 0.05, resume_move);
        last_jump_s = ctx.clock->now_s();
        flat_stall_steps_ = 0;
        return true;
    };

    for (int step = 0; step < max_steps && !ctx.should_stop(); ++step) {
        if (deadline_s > 0.0 && ctx.clock->now_s() >= deadline_s) {
            joy.release_move();
            last_hold_motion_clock_s_ = -1.0;
            break;
        }
        // 持续按住左摇杆期间，上一步 capture() 之后经历的 VO/ONNX/自动跳等待挂钟耗时均在真实奔走，
        // 统一补记入本拍 dt_s（或在停步转向/到位前结算），彻底消除小地图与实际步速的 1.5~2x 滞后。
        double carryover_dt = 0.0;
        if (joy.is_multitouch() && joy.is_moving() && last_hold_motion_clock_s_ >= 0.0) {
            carryover_dt = std::clamp(ctx.clock->now_s() - last_hold_motion_clock_s_, 0.0, 0.85);
        } else {
            last_hold_motion_clock_s_ = -1.0;
        }

        const Pose2D p = pose_.pose();
        if (std::hypot(goal.center_x() - p.x, goal.center_y() - p.y) <= kArrivalRadiusTiles) {
            joy.release_move();
            last_hold_motion_clock_s_ = -1.0;
            publish_state(status, goal, path, false);
            return true;
        }
        while (wp_idx + 1u < path.size() &&
               std::hypot(path[wp_idx].center_x() - p.x, path[wp_idx].center_y() - p.y) <= kWaypointAdvanceRadiusTiles) {
            ++wp_idx;
        }

        const TileCoord next_wp = path[wp_idx];
        const Point start_g{std::clamp(static_cast<int>(std::floor(p.x)), 0, std::max(0, grid_.width() - 1)),
                            std::clamp(static_cast<int>(std::floor(p.y)), 0, std::max(0, grid_.height() - 1))};
        const double desired_yaw =
            normalize_angle_deg(std::atan2(next_wp.center_x() - p.x, -(next_wp.center_y() - p.y)) * kRadToDeg);
        const double yaw_err = angle_diff_deg(desired_yaw, p.yaw_deg);
        const double eff_deg_per_px = std::clamp(
            effective_deg_per_camera_px(ctx.mapper ? ctx.mapper->frame_height() : 0),
            0.08, 0.45);
        const double dist_to_wp = std::hypot(next_wp.center_x() - p.x, next_wp.center_y() - p.y);
        // 上限从 0.48s 提到 1.20s：走 1 格 @ v_walk=1.30 需 0.77s，旧的 0.48s
        // 使每拍恒定少推 38%，拍末 release_move 后下一拍重新推出，
        // 表现就是「走着走着摇杆被拉下一小节」。
        const double step_dt = std::clamp(dist_to_wp / std::max(0.5, calib_.v_walk), 0.12, 1.20);
        const bool need_jump = grid_.requires_jump(next_wp.gx, next_wp.gy);
        // 多指模式下遇到规划跳跃格 (Cliff1/NarrowRiver) 严禁先松左手摇杆，保持前推并发 contact 2 翻越台子；
        // 单指无障碍模式保持先松摇杆再单指点击跳跃钮的零冲突契约。
        const bool release_after = (!joy.is_multitouch() && need_jump) || (!keep_holding && (step + 1 == max_steps));

        double applied_cam_dx = 0.0;
        double actual_move_dt = step_dt;
        double post_yaw = p.yaw_deg;
        double move_rel_deg = 0.0;
        double move_t0 = ctx.clock->now_s();

        if (joy.is_multitouch()) {
            if (std::abs(yaw_err) > 55.0) {
                // 偏航角 > 55°：先结算结转步时并短停多段平滑把镜头转正到近正前方（<= 25°），段间间隔 120ms 防吞段；
                // 逐段调用 record_yaw_delta 记账，避免将起步前静止大转角混入 walk_dyaw_deg_。
                if (carryover_dt > 0.01) {
                    const double carry_rel = stick_angle_to_rel_deg(joy.current_angle_rad());
                    (void)record_motion(empty_img, empty_img, MotionCommand{carryover_dt, true, false, carry_rel, 1.0, 0.0});
                    carryover_dt = 0.0;
                }
                joy.release_move();
                last_hold_motion_clock_s_ = -1.0;
                double cur_yaw = pose_.pose().yaw_deg;
                for (int turn_i = 0; turn_i < 6 && !ctx.should_stop(); ++turn_i) {
                    const double rem_err = angle_diff_deg(desired_yaw, cur_yaw);
                    if (std::abs(rem_err) <= 25.0) break;
                    const double seg_dx = std::clamp(rem_err / eff_deg_per_px, -180.0, 180.0);
                    if (std::abs(seg_dx) < 4.0) break;
                    (void)joy.drag_camera(seg_dx, 0.0, 8, 0.025, /*resume_move=*/false);
                    const double applied_deg = seg_dx * eff_deg_per_px;
                    (void)record_yaw_delta(static_cast<float>(applied_deg));
                    cur_yaw = pose_.pose().yaw_deg;
                    if (!ctx.should_stop() && std::abs(angle_diff_deg(desired_yaw, cur_yaw)) > 25.0) {
                        ctx.clock->sleep_s(0.12);
                    }
                }
                if (ctx.should_stop()) break;
                pose_.reset_visual_window();
                if (auto post_turn_cap = ctx.frames->capture(); post_turn_cap.ok() && !post_turn_cap.value.empty()) {
                    prev_buf = std::move(post_turn_cap.value);
                    have_ref_in_prev_buf = true;
                }
                post_yaw = cur_yaw;
                move_rel_deg = angle_diff_deg(desired_yaw, post_yaw);
                const double stick_angle = (-kNavPi * 0.5) + move_rel_deg * kDegToRad;
                move_t0 = ctx.clock->now_s();
                (void)joy.step_move(stick_angle, 1.0, step_dt, release_after);
            } else if (std::abs(yaw_err) > 10.0) {
                // 中小偏航差 (10°..55°)：保持左手摇杆持续按住不松手，同时并发用 contact 1 柔和追正相机。
                applied_cam_dx = std::clamp(yaw_err * 0.65 / eff_deg_per_px, -110.0, 110.0);
                const double mid_yaw = normalize_angle_deg(p.yaw_deg + 0.5 * applied_cam_dx * eff_deg_per_px);
                post_yaw = normalize_angle_deg(p.yaw_deg + applied_cam_dx * eff_deg_per_px);
                const double mid_stick = (-kNavPi * 0.5) + angle_diff_deg(desired_yaw, mid_yaw) * kDegToRad;
                move_rel_deg = angle_diff_deg(desired_yaw, post_yaw);
                const double post_stick = (-kNavPi * 0.5) + move_rel_deg * kDegToRad;

                move_t0 = ctx.clock->now_s();
                (void)joy.push(mid_stick, 1.0);
                const Image& pre_jump_f_mid = have_ref_in_prev_buf ? prev_buf : (step > 0 ? out_cur_frame : prev_frame);
                if (options_.auto_jump_on_prompt && !pre_jump_f_mid.empty() &&
                    ::petit::JumpPromptDetector::is_visible(pre_jump_f_mid.view(), *ctx.mapper) &&
                    (ctx.clock->now_s() - last_jump_s) >= 0.55) {
                    (void)joy.tap_slot("jump_button", 0.05, /*resume_move=*/true);
                    last_jump_s = ctx.clock->now_s();
                    flat_stall_steps_ = 0;
                }
                const double cam_t0 = ctx.clock->now_s();
                (void)joy.drag_camera(applied_cam_dx, 0.0, 8, 0.025, /*resume_move=*/true);
                if (ctx.should_stop()) break;
                const double cam_elapsed = std::max(0.0, ctx.clock->now_s() - cam_t0);
                const double rem_dt = std::max(0.02, step_dt - cam_elapsed);
                actual_move_dt = cam_elapsed + rem_dt;
                (void)joy.step_move(post_stick, 1.0, rem_dt, release_after);
            } else {
                move_rel_deg = angle_diff_deg(desired_yaw, p.yaw_deg);
                const double stick_angle = (-kNavPi * 0.5) + move_rel_deg * kDegToRad;
                move_t0 = ctx.clock->now_s();
                const Image& pre_jump_f = have_ref_in_prev_buf ? prev_buf : (step > 0 ? out_cur_frame : prev_frame);
                if (options_.auto_jump_on_prompt && !pre_jump_f.empty() &&
                    ::petit::JumpPromptDetector::is_visible(pre_jump_f.view(), *ctx.mapper) &&
                    (ctx.clock->now_s() - last_jump_s) >= 0.55) {
                    (void)joy.push(stick_angle, 1.0);
                    (void)joy.tap_slot("jump_button", 0.05, /*resume_move=*/true);
                    last_jump_s = ctx.clock->now_s();
                    flat_stall_steps_ = 0;
                }
                (void)joy.step_move(stick_angle, 1.0, step_dt, release_after);
            }
        } else {
            // 单指 Accessibility 模式：死区收为 26° 优先靠斜推 move_rel_deg 微调，减少停步切指。
            const bool turn_cam = std::abs(yaw_err) > 26.0;
            applied_cam_dx = turn_cam ? std::clamp(yaw_err / eff_deg_per_px, -95.0, 95.0) : 0.0;
            if (turn_cam) {
                (void)joy.drag_camera(applied_cam_dx, 0.0, 6, 0.025, false);
                if (ctx.should_stop()) break;
            }
            post_yaw = normalize_angle_deg(p.yaw_deg + applied_cam_dx * eff_deg_per_px);
            move_rel_deg = angle_diff_deg(desired_yaw, post_yaw);
            const double stick_angle = (-kNavPi * 0.5) + move_rel_deg * kDegToRad;
            move_t0 = ctx.clock->now_s();
            (void)joy.step_move(stick_angle, 1.0, step_dt, release_after);
        }

        if (need_jump && !ctx.should_stop()) {
            const bool keep_push_during_jump = joy.is_multitouch() && !release_after;
            (void)joy.tap_slot("jump_button", 0.05, keep_push_during_jump);
            last_jump_s = ctx.clock->now_s();
            if (keep_push_during_jump && !ctx.should_stop()) {
                ctx.clock->sleep_s(0.16);
                actual_move_dt += 0.16;
            }
        }
        if (ctx.should_stop()) break;

        last_status_.assign(status.data(), status.size());
        last_goal_ = goal;
        if (&path != &last_path_) last_path_ = path;

        const bool still_holding = joy.is_multitouch() && !release_after && joy.is_moving();
        auto cur_cap = ctx.frames->capture();
        const double post_cap_s = ctx.clock->now_s();
        double accounted_dt = carryover_dt + actual_move_dt;
        if (still_holding) {
            const double wall_dt = std::max(actual_move_dt, post_cap_s - move_t0);
            accounted_dt = std::clamp(carryover_dt + wall_dt, actual_move_dt, 2.0);
            last_hold_motion_clock_s_ = post_cap_s;
        } else {
            last_hold_motion_clock_s_ = -1.0;
        }
        MotionCommand mcmd{accounted_dt, true, false, move_rel_deg, 1.0, applied_cam_dx};

        if (cur_cap.ok() && !cur_cap.value.empty()) {
            const bool use_prev_buf = have_ref_in_prev_buf || step > 0 || aliased;
            if (!have_ref_in_prev_buf && (step > 0 || aliased)) {
                prev_buf = std::move(out_cur_frame);
            }
            out_cur_frame = std::move(cur_cap.value);
            (void)record_motion(use_prev_buf ? prev_buf : prev_frame, out_cur_frame, mcmd);
            have_ref_in_prev_buf = false;
            // 无论当前栅格是否标为 Cliff1，只要实时画面弹出黄色跳跃提示（如半格偏移的 1 层台子），立刻并发按跳翻越！
            if (try_auto_jump_on_prompt(out_cur_frame, !release_after) && joy.is_multitouch() &&
                !release_after && !ctx.should_stop()) {
                ctx.clock->sleep_s(0.16);
            }
        } else {
            (void)record_motion(empty_img, empty_img, mcmd);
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
            } else {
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
            if (stall_.is_stalled() && stall_.last_sample_was_zero_motion()) {
                // 平地行进碰河/碰屋檐：按边独立累计真实有效 VO 零位移（低纹理雪地/大转角失配帧
                // last_sample_was_zero_motion() == false 绝不误记，切新绕行边 flat_stall_steps_ 从 0 重计），
                // 同时保留公共 stall_ 状态供外层 task_assist/coast_navigator 正常消费！
                ++flat_stall_steps_;
                const bool edge_blk = grid_.record_jump_failure(jedge);
                const bool adj_blk = extra_adj_edge && grid_.record_jump_failure(adj_edge);
                if ((edge_blk || adj_blk) && flat_stall_steps_ >= 2) {
                    flat_stall_steps_ = 0;
                    joy.release_all();
                    return false;
                }
            } else if (stall_.stuck_count() == 0) {
                flat_stall_steps_ = 0;
                grid_.record_jump_success(jedge);
                if (extra_adj_edge) grid_.record_jump_success(adj_edge);
            }
        }

        const Pose2D after_p = pose_.pose();
        if (std::hypot(goal.center_x() - after_p.x, goal.center_y() - after_p.y) <= kArrivalRadiusTiles) {
            joy.release_move();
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
