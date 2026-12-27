#include "petit/nav/start_point_navigator.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <string>

#include "../task_internal.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/common/input/input_guards.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/task_recovery.hpp"

namespace petit::nav {

namespace {

constexpr double kPi = std::numbers::pi;

void emit_start_point_reset_event(TaskContext& ctx,
                                  std::string_view task_tag,
                                  double x,
                                  double y,
                                  std::string_view island_id) {
    const std::string_view opt_name = init_start_point_option_for_tag(task_tag);
    const std::string_view action_name = action_name_for_nav_tag(task_tag);
    if (opt_name.empty()) {
        return;
    }
    JsonValue metric = JsonValue::object();
    metric.set("event", "start_point_calibrated");
    metric.set("task_tag", std::string(task_tag));
    metric.set("task_name", std::string(action_name));
    metric.set("reset_option", std::string(opt_name));
    metric.set("reset_value", "off");
    metric.set("x", x);
    metric.set("y", y);
    if (!island_id.empty()) {
        metric.set("island_id", std::string(island_id));
    }
    ::petit::common::ProtocolEmitter([&ctx](std::string_view line) { ctx.emit_log(line); })
        .emit_metric_json(metric);
}

// 用统一视觉/AI 管线在单帧中检测白线或指定铺路材质，返回 RouteObservation 与可选回线引导规划。
struct RouteLineProbe {
    bool on_line = false;
    bool line_visible = false;
    double heading_rad = -kPi * 0.5;
    double approach_angle_rad = -kPi * 0.5;
    double dist_px = 0.0;
};

RouteLineProbe probe_route_line_in_frame(TaskContext& ctx,
                                         const ImageView& frame,
                                         const StartPointNavConfig& cfg,
                                         double cur_heading_rad) {
    RouteLineProbe out{};
    out.heading_rad = cur_heading_rad;
    if (frame.empty() || !ctx.mapper) {
        return out;
    }
    // 补齐起手路线探测的 ScopedFramePerception 绑定，使内陆分割与同帧视觉观测共享帧上下文与降采样缓存。
    perception::FramePerception local_fp;
    std::optional<perception::onnx::ScopedFramePerception> local_fp_scope;
    if (!perception::onnx::ScopedFramePerception::matches_frame(frame)) {
        local_fp.reset_for_frame(frame, 0u);
        local_fp_scope.emplace(local_fp, /*detach_on_exit=*/true);
    }
    const bool is_white_line = cfg.route_material.empty() || cfg.route_material == "white_line";
    Image nn_wl;
    Image nn_water;
    Image nn_soil;
    Image fused_mask;
    const bool want_ai = cfg.use_onnx && (cfg.line_detector != "cv");
    const InlandSegmenterAI* inland_ai =
        (is_white_line && want_ai && ctx.coastal_ai != nullptr)
            ? ctx.coastal_ai->resolve_inland_segmenter("v7", ctx.resolver)
            : nullptr;
    if (inland_ai != nullptr && inland_ai->ready()) {
        if (auto seg = inland_ai->segment(frame); seg.has_value()) {
            if (!seg->white_line_mask.empty()) nn_wl = seg->white_line_mask.clone();
            if (!seg->water_mask.empty()) nn_water = seg->water_mask.clone();
            if (!seg->soil_mask.empty()) nn_soil = seg->soil_mask.clone();
        }
    }
    const int server_minute = (cfg.now_epoch_sec_override > 0)
                                  ? common::utc8_minute_of_day(cfg.now_epoch_sec_override)
                                  : -1;
    LineObservation obs{};
    if (is_white_line) {
        fused_mask = fuse_all_day_white_line_mask(
            frame, nn_wl.view(), nn_water.view(), ctx.mapper, nn_soil.view());
        obs = observe_route(frame, *ctx.mapper, cur_heading_rad, "white_line", cfg.custom_hsv,
                            server_minute, cfg.sunrise, cfg.sunset, /*wood_stations=*/false,
                            /*returning=*/false, fused_mask.view(), nn_water.view(), nn_soil.view(),
                            /*prefer_neural_white_line=*/!nn_wl.empty(), /*pre_fused_white_line=*/true);
    } else {
        obs = observe_route(frame, *ctx.mapper, cur_heading_rad, cfg.route_material, cfg.custom_hsv,
                            server_minute, cfg.sunrise, cfg.sunset, /*wood_stations=*/false,
                            /*returning=*/false);
    }
    if (obs.status == RouteStatus::Follow || obs.status == RouteStatus::Ambiguous) {
        out.on_line = true;
        out.line_visible = true;
        out.heading_rad = obs.heading;
        out.approach_angle_rad = obs.angle;
        out.dist_px = std::hypot(static_cast<double>(obs.nearest.x - obs.feet.x),
                                 static_cast<double>(obs.nearest.y - obs.feet.y));
        return out;
    }
    GuideBackConfig gb_cfg{};
    gb_cfg.max_dist_px_720 = 560.0;
    gb_cfg.min_off_px_720 = 0.0;
    gb_cfg.min_area_px_720 = 100;
    const ImageView pre_mask = is_white_line ? fused_mask.view() : obs.mask.view();
    if (auto plan = guide_back_to_line(frame, *ctx.mapper, obs, cur_heading_rad,
                                       is_white_line ? std::string_view("white_line")
                                                     : std::string_view(cfg.route_material),
                                       cfg.custom_hsv, server_minute, cfg.sunrise, cfg.sunset,
                                       pre_mask, gb_cfg);
        plan.has_value() && plan->found) {
        out.line_visible = true;
        out.heading_rad = cur_heading_rad;
        out.approach_angle_rad = plan->angle;
        out.dist_px = plan->dist_px;
    }
    return out;
}

} // namespace

PatrolNavMode parse_patrol_nav_mode(std::string_view raw, PatrolNavMode fallback) noexcept {
    if (raw.empty()) return fallback;
    if (common::ieq_ascii(raw, "map_patrol") || common::ieq_ascii(raw, "map")) {
        return PatrolNavMode::MapPatrol;
    }
    if (common::ieq_ascii(raw, "white_line") || common::ieq_ascii(raw, "paving") ||
        common::ieq_ascii(raw, "tile")) {
        return PatrolNavMode::WhiteLine;
    }
    if (common::ieq_ascii(raw, "coastal_visual") || common::ieq_ascii(raw, "river_visual") ||
        common::ieq_ascii(raw, "visual")) {
        return PatrolNavMode::Visual;
    }
    return fallback;
}

std::string_view patrol_nav_mode_wire_name(PatrolNavMode mode,
                                           std::string_view visual_wire) noexcept {
    switch (mode) {
    case PatrolNavMode::MapPatrol: return "map_patrol";
    case PatrolNavMode::WhiteLine: return "white_line";
    case PatrolNavMode::Visual: return visual_wire;
    }
    return visual_wire;
}

std::string_view init_start_point_option_for_tag(std::string_view task_tag) noexcept {
    if (common::ieq_ascii(task_tag, "coastal_fishing")) return "CoastalFish_InitStartPoint";
    if (common::ieq_ascii(task_tag, "river_fishing")) return "RiverFish_InitStartPoint";
    if (common::ieq_ascii(task_tag, "pond_fishing")) return "PondFish_InitStartPoint";
    if (common::ieq_ascii(task_tag, "coastal_pickup")) return "CoastalPickup_InitStartPoint";
    if (common::ieq_ascii(task_tag, "woodcutting")) return "Wood_InitStartPoint";
    if (common::ieq_ascii(task_tag, "flower_picking")) return "Flower_InitStartPoint";
    return {};
}

std::string_view action_name_for_nav_tag(std::string_view task_tag) noexcept {
    if (common::ieq_ascii(task_tag, "coastal_fishing")) return "PetitCoastalFishing";
    if (common::ieq_ascii(task_tag, "river_fishing")) return "PetitRiverFishing";
    if (common::ieq_ascii(task_tag, "pond_fishing")) return "PetitInlandLakeFishing";
    if (common::ieq_ascii(task_tag, "coastal_pickup")) return "PetitCoastalPickup";
    if (common::ieq_ascii(task_tag, "woodcutting")) return "PetitAutoWoodcutting";
    if (common::ieq_ascii(task_tag, "flower_picking")) return "PetitAutoFlowerPicking";
    return {};
}

std::optional<TaskStartPoint> find_task_start_point(const UserMapOverrides& ov,
                                                    std::string_view task_tag) {
    if (task_tag.empty()) return std::nullopt;
    for (const auto& sp : ov.start_points) {
        if (common::ieq_ascii(sp.task_tag, task_tag)) {
            return sp;
        }
    }
    return std::nullopt;
}

void upsert_task_start_point(UserMapOverrides& ov, const TaskStartPoint& pt) {
    if (pt.task_tag.empty()) return;
    for (auto& existing : ov.start_points) {
        if (common::ieq_ascii(existing.task_tag, pt.task_tag)) {
            existing = pt;
            return;
        }
    }
    ov.start_points.push_back(pt);
}

StartPointNavResult calibrate_task_start_point(TaskContext& ctx,
                                               const StartPointNavConfig& cfg) {
    StartPointNavResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "初始化导航点缺少核心上下文";
        return res;
    }
    NavSession nav;
    NavSessionOptions opt{};
    opt.use_cached_map = true;
    opt.allow_initial_map_open = cfg.allow_initial_map_open;
    opt.island_id = cfg.island_id;
    opt.pi_root = cfg.pi_root;
    opt.auto_jump_on_prompt = cfg.auto_jump;
    if (!nav.try_attach(ctx, cfg.task_tag, opt)) {
        res.ok = false;
        if (ctx.should_stop()) {
            res.message = "初始化导航点已停止";
            return res;
        }
        res.message = "未找到当前岛屿的离线地图缓存，请先运行「初始化岛屿地图」后再初始化导航点";
        ::petit::detail::emit_warn(ctx, res.message);
        return res;
    }
    NavIdleGuard idle_guard{&nav, &ctx};
    if (!nav.has_map_anchor() && cfg.allow_initial_map_open && !ctx.should_stop()) {
        (void)nav.maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true);
    }
    if (!nav.has_map_anchor() && !nav.pose_estimator_mut().has_anchor()) {
        res.ok = false;
        res.message = "大地图未能定位角色当前坐标，初始化导航点未保存（请重试）";
        ::petit::detail::emit_warn(ctx, res.message);
        return res;
    }
    const Pose2D p = nav.pose();
    TaskStartPoint sp{};
    sp.task_tag = cfg.task_tag;
    sp.x = std::round(p.x * 100.0) / 100.0;
    sp.y = std::round(p.y * 100.0) / 100.0;
    sp.yaw_deg = std::round(p.yaw_deg * 10.0) / 10.0;
    sp.has_yaw = p.yaw_known;
    sp.label = std::string(action_name_for_nav_tag(cfg.task_tag));

    auto& ov = nav.overrides_mut();
    if (ov.island_id.empty()) {
        ov.island_id = nav.island_id();
    }
    upsert_task_start_point(ov, sp);
    ++ov.revision;
    if (!nav.island_dir().empty()) {
        const auto saved = save_user_overrides(nav.island_dir() / "user_overrides.json", ov);
        if (!saved.ok()) {
            res.ok = false;
            res.message = "保存任务开始点失败: " + saved.error;
            ::petit::detail::emit_err(ctx, res.message);
            return res;
        }
    }

    res.ok = true;
    res.initialized_start_point = true;
    res.used_map_nav = true;
    res.arrived = true;
    res.start_tile = TileCoord{
        static_cast<int>(std::floor(sp.x)),
        static_cast<int>(std::floor(sp.y)),
    };
    res.message = "已识别并保存当前位置(" + std::to_string(res.start_tile.gx) + "," +
                  std::to_string(res.start_tile.gy) + ")为任务开始点，将自动关闭「初始化导航点」开关";
    ::petit::detail::emit_ok(ctx, res.message);
    emit_start_point_reset_event(ctx, cfg.task_tag, sp.x, sp.y, nav.island_id());
    return res;
}

bool detect_and_step_onto_route_line(TaskContext& ctx,
                                     VirtualJoystick& joy,
                                     const StartPointNavConfig& cfg,
                                     double* out_heading_rad,
                                     bool allow_scan_turn) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        return false;
    }
    const double scale = std::max(0.25, ctx.mapper->scale());
    double cur_heading = -kPi * 0.5;
    const int max_scans = allow_scan_turn ? 4 : 1;

    for (int scan = 0; scan < max_scans && !ctx.should_stop(); ++scan) {
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            return false;
        }
        RouteLineProbe probe = probe_route_line_in_frame(ctx, cap.value.view(), cfg, cur_heading);
        if (probe.on_line) {
            if (out_heading_rad != nullptr) *out_heading_rad = probe.heading_rad;
            ::petit::detail::emit_info(ctx, "已位于白线/地砖路线上，停用地图寻路并立即切入沿线寻路");
            return true;
        }
        if (probe.line_visible) {
            ::petit::detail::emit_info(ctx, "视野内发现白线/地砖路线，自动走上路线并切换为沿线寻路……");
            for (int step = 0; step < 6 && !ctx.should_stop(); ++step) {
                const double dist_720 = probe.dist_px / scale;
                const double dur = std::clamp(dist_720 / 260.0, 0.16, 0.52);
                if (!joy.step_move(probe.approach_angle_rad, 0.85, dur, /*release_after=*/true)) {
                    break;
                }
                auto next_cap = ctx.frames->capture();
                if (!next_cap.ok() || next_cap.value.empty()) break;
                probe = probe_route_line_in_frame(ctx, next_cap.value.view(), cfg, cur_heading);
                if (probe.on_line) {
                    if (out_heading_rad != nullptr) *out_heading_rad = probe.heading_rad;
                    ::petit::detail::emit_ok(ctx, "已自动走上白线/地砖路线，停止地图寻路并按任务设置启动");
                    return true;
                }
                if (!probe.line_visible) {
                    break;
                }
            }
            // 即便尚未完全居中但已紧贴路线，仍交给白线寻路的开局对准逻辑平滑接管。
            if (probe.line_visible && (probe.dist_px / scale) <= 130.0) {
                if (out_heading_rad != nullptr) *out_heading_rad = probe.heading_rad;
                return true;
            }
        }
        if (scan + 1 < max_scans && !ctx.should_stop()) {
            // 柔和水平旋转 90° 扫描周边地面白线/地砖。
            (void)joy.drag_camera(420.0, 0.0, 8, 0.02, false);
            ctx.clock->sleep_s(0.12);
        }
    }
    return false;
}

bool navigate_session_to_tile(NavSession& nav,
                              TaskContext& ctx,
                              VirtualJoystick& joy,
                              TileCoord goal,
                              double timeout_s,
                              double arrival_radius_tiles,
                              const std::function<bool(const Image&, double dist_tiles)>& early_stop_cb) {
    if (!nav.active() || !ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        return false;
    }
    const double deadline = ctx.clock->now_s() + std::clamp(timeout_s, 3.0, 600.0);
    if (!nav.has_map_anchor() && !nav.pose_estimator_mut().has_anchor()) {
        if (!nav.maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/false, /*force=*/true)) {
            return false;
        }
    }
    if (!nav.pose().yaw_known && !nav.camera_yaw_verified() && ctx.clock->now_s() + 6.0 < deadline) {
        (void)nav.verify_camera_yaw_by_forward_probe(ctx, joy, /*allow_turn_retry=*/true);
    }

    Image last_frame;
    if (auto cap0 = ctx.frames->capture(); cap0.ok() && !cap0.value.empty()) {
        last_frame = std::move(cap0.value);
    }
    ::petit::MoveReleaseGuard move_guard(&joy);
    int stall_streak = 0;

    while (!ctx.should_stop() && ctx.clock->now_s() < deadline) {
        (void)nav.poll_overrides();
        const Pose2D p = nav.pose();
        const double dist = std::hypot(goal.center_x() - p.x, goal.center_y() - p.y);
        if (dist <= std::max(0.9, arrival_radius_tiles)) {
            nav.flush_held_motion(ctx, joy, /*release_after=*/true);
            return true;
        }
        if (early_stop_cb && !last_frame.empty() && early_stop_cb(last_frame, dist)) {
            nav.flush_held_motion(ctx, joy, /*release_after=*/true);
            return true;
        }
        const auto path = nav.plan_path_to(goal, /*allow_cliff_jump=*/true);
        if (path.empty()) {
            nav.flush_held_motion(ctx, joy, /*release_after=*/true);
            return false;
        }
        const double rem_s = std::max(0.0, deadline - ctx.clock->now_s());
        if (rem_s < 1.0) break;
        const int step_budget = std::clamp(static_cast<int>((rem_s - 0.3) / 1.1), 1, 6);
        Image cur_frame;
        const bool reached = nav.step_along_path(
            ctx, joy, last_frame, cur_frame, path, step_budget, "to_start",
            /*keep_holding=*/true, deadline);
        if (!cur_frame.empty()) {
            last_frame = std::move(cur_frame);
        }
        const Pose2D after_p = nav.pose();
        const double after_dist = std::hypot(goal.center_x() - after_p.x, goal.center_y() - after_p.y);
        if (reached || after_dist <= std::max(0.9, arrival_radius_tiles)) {
            nav.flush_held_motion(ctx, joy, /*release_after=*/true);
            return true;
        }
        if (early_stop_cb && !last_frame.empty() && early_stop_cb(last_frame, after_dist)) {
            nav.flush_held_motion(ctx, joy, /*release_after=*/true);
            return true;
        }
        if (nav.stall_detector_mut().is_stalled()) {
            nav.flush_held_motion(ctx, joy, /*release_after=*/true);
            ++stall_streak;
            const bool did_reprobe =
                (ctx.clock->now_s() + 2.5 < deadline) ? nav.maybe_reprobe(ctx, true, false) : false;
            if (!did_reprobe && !ctx.should_stop()) {
                (void)joy.step_move(VirtualJoystick::kPi * 0.5, 0.90, 0.35, true);
                if (!ctx.should_stop()) {
                    const double side_ang = ((stall_streak % 2) == 1) ? 0.0 : VirtualJoystick::kPi;
                    (void)joy.step_move(side_ang, 1.0, 0.50, true);
                }
            }
            nav.stall_detector_mut().reset();
            // 脱困或开图重锚后立即刷新参考帧，杜绝下一轮 step=0 拿旧帧作差把退步/顶墙误判为穿墙推进。
            if (!ctx.should_stop()) {
                if (auto fc = ctx.frames->capture(); fc.ok() && !fc.value.empty()) {
                    last_frame = std::move(fc.value);
                }
            }
            if (stall_streak >= 6) {
                return false;
            }
        } else {
            if ((dist - after_dist) >= 2.0) {
                stall_streak = 0;
            }
            // 按检查点密度档位（low/medium/high）决定是否在长途前往开始点中途开图校准。
            if (ctx.clock->now_s() + 4.5 < deadline && nav.is_reprobe_due(ctx, /*include_long_leg=*/true)) {
                nav.flush_held_motion(ctx, joy, /*release_after=*/true);
                (void)nav.maybe_reprobe(ctx, false, false, /*force=*/true);
            }
        }
    }
    nav.flush_held_motion(ctx, joy, /*release_after=*/true);
    return false;
}

StartPointNavResult navigate_to_task_start_point(TaskContext& ctx,
                                                 VirtualJoystick& joy,
                                                 const StartPointNavConfig& cfg) {
    StartPointNavResult res{};
    if (cfg.init_start_point) {
        return calibrate_task_start_point(ctx, cfg);
    }
    if (!cfg.map_nav_to_start) {
        res.ok = true;
        res.used_map_nav = false;
        res.arrived = true;
        return res;
    }
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || ctx.should_stop()) {
        res.ok = false;
        res.message = "地图寻路到开始点缺少核心上下文";
        return res;
    }

    // 局部作用域 NavSession：抵达开始点后随作用域结束自动销毁并发布 idle，彻底停用地图寻路。
    NavSession nav;
    NavSessionOptions opt{};
    apply_checkpoint_density(parse_map_checkpoint_density(cfg.map_checkpoint_density), opt);
    opt.use_cached_map = true;
    opt.allow_initial_map_open = cfg.allow_initial_map_open;
    opt.island_id = cfg.island_id;
    opt.pi_root = cfg.pi_root;
    opt.auto_jump_on_prompt = cfg.auto_jump;
    opt.unstuck = cfg.unstuck;
    const bool attached = nav.try_attach(ctx, cfg.task_tag, opt);
    NavIdleGuard idle_guard{&nav, &ctx};

    if (attached) {
        if (const auto sp = find_task_start_point(nav.overrides(), cfg.task_tag); sp.has_value()) {
            res.used_map_nav = true;
            res.start_tile = TileCoord{
                static_cast<int>(std::floor(sp->x)),
                static_cast<int>(std::floor(sp->y)),
            };
            ::petit::detail::emit_info(
                ctx, "启用地图寻路前往已标定开始点(" + std::to_string(res.start_tile.gx) + "," +
                         std::to_string(res.start_tile.gy) + ")……");
            bool spotted_line_early = false;
            auto early_cb = [&](const Image& frame, double dist_tiles) -> bool {
                if (!cfg.seek_white_line_on_arrival || dist_tiles > 5.5) {
                    return false;
                }
                const auto probe = probe_route_line_in_frame(ctx, frame.view(), cfg, -kPi * 0.5);
                if (probe.on_line || probe.line_visible) {
                    spotted_line_early = true;
                    return true;
                }
                return false;
            };
            const bool arrived = navigate_session_to_tile(
                nav, ctx, joy, res.start_tile, cfg.timeout_s, /*arrival_radius_tiles=*/1.8, early_cb);
            res.arrived = arrived || spotted_line_early;
            if (cfg.seek_white_line_on_arrival && !ctx.should_stop()) {
                (void)::petit::lock_top_down_pitch(ctx, joy, 4);
                res.white_line_acquired = detect_and_step_onto_route_line(
                    ctx, joy, cfg, &res.acquired_heading_rad, /*allow_scan_turn=*/true);
                if (res.white_line_acquired) {
                    res.arrived = true;
                }
            }
            res.message = res.arrived ? "已抵达任务开始点并停止地图寻路，交由任务既定模式启动"
                                      : "地图寻路未能完全抵达开始点，将继续按任务设定尝试运行";
            ::petit::detail::emit_info(ctx, res.message);
            return res;
        }
    }

    // 未标定显式开始点时：海边任务若开启子配置「不在海边时先自动寻路到海边」，自动导航至海岸后停用地图寻路。
    if (cfg.auto_nav_to_coast) {
        if (!attached && !cfg.allow_uncached_map_fallback) {
            res.ok = true;
            res.used_map_nav = false;
            res.arrived = false;
            return res;
        }
        res.used_map_nav = true;
        ::petit::detail::emit_info(ctx, "未标定固定开始点，按子配置先使用地图自动寻路前往海边……");
        const auto cn = nav.navigate_to_coast(
            ctx, joy, cfg.timeout_s, cfg.allow_uncached_map_fallback);
        res.arrived = cn.arrived;
        if (cfg.seek_white_line_on_arrival && !ctx.should_stop()) {
            (void)::petit::lock_top_down_pitch(ctx, joy, 4);
            res.white_line_acquired = detect_and_step_onto_route_line(
                ctx, joy, cfg, &res.acquired_heading_rad, /*allow_scan_turn=*/true);
        }
        res.message = cn.arrived ? "已通过地图寻路抵达海边并停止地图寻路，交由任务既定模式启动"
                                 : ("地图寻路前往海边未完全到位：" + cn.message);
        ::petit::detail::emit_info(ctx, res.message);
        return res;
    }

    // 非海边任务且尚未标定开始点：若当前视野已见白线/地砖则直接走上路线起步，否则给出明确提示。
    if (cfg.seek_white_line_on_arrival && !ctx.should_stop()) {
        (void)::petit::lock_top_down_pitch(ctx, joy, 4);
        res.white_line_acquired = detect_and_step_onto_route_line(
            ctx, joy, cfg, &res.acquired_heading_rad, /*allow_scan_turn=*/false);
        if (res.white_line_acquired) {
            res.arrived = true;
            res.message = "视野内已直接识别到白线/地砖路线，已走上路线并停用地图寻路";
            return res;
        }
    }
    res.arrived = false;
    res.message = "尚未标定本任务的地图开始点：请先站到路线起点开启「初始化导航点」运行一次完成标定，或在岛屿地图编辑器中标定开始点";
    ::petit::detail::emit_warn(ctx, res.message);
    return res;
}

} // namespace petit::nav
