#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <vector>

#include "../task_internal.hpp"
#include "petit/axe_probe.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/common/math/angle.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/nav/woodcut_orchard.hpp"
#include "petit/nav/woodcut_side.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "woodcut_hold.hpp"
#include "woodcut_low_angle.hpp"
#include "woodcut_wl_hooks.hpp"

namespace petit::nav {

namespace {

constexpr double kPi = std::numbers::pi;

} // namespace

bool WoodcutHooks::is_bag_or_tool_stopped(const ImageView& view) const {
    if (ctx_.ocr == nullptr || ctx_.mapper == nullptr || view.empty()) return false;
    const auto hits = petit::detail::ocr_roi(ctx_, view, ctx_.mapper->roi("center_toast"));
    return perception::default_ui_lexicon().is_bag_or_tool_stop(perception::extract_ocr_texts(hits));
}

services::ServiceContext WoodcutHooks::make_service_context() {
    services::ServiceContext sctx = petit::detail::make_service_context(ctx_);
    sctx.capture_frame = [this]() -> Result<Image> {
        Image f = capture();
        if (f.empty()) {
            return Result<Image>::failure(ErrorCode::PerceptionEmptyFrame, "白线砍树抓帧失败");
        }
        return Result<Image>::success(std::move(f));
    };
    sctx.is_stopping = [this]() { return stopped(); };
    return sctx;
}

services::GuardPolicy WoodcutHooks::make_eat_policy(bool allow_eat_flag, VirtualJoystick& joy) {
    // 砍树场景严格禁止打开工具轮盘（allow_tool_wheel=false），进食前由策略钩子安全松开摇杆。
    services::GuardPolicy policy = services::GuardPolicy::woodcutting();
    policy.allow_eat = allow_eat_flag;
    policy.release_joystick = [&joy]() { joy.release_all(TouchReleaseReason::Interact); };
    return policy;
}

bool WoodcutHooks::is_low_stamina_now(const ImageView& view, VirtualJoystick& joy) {
    if (!ctx_.food || view.empty()) return false;
    eat_service_.bag_backoff() = ctx_.food->bag_backoff();
    services::ServiceContext sctx = make_service_context();
    perception::FramePerception fp;
    fp.reset_for_frame(view, ++observe_frame_seq_);
    const auto v = eat_service_.evaluate_stamina(
        sctx, fp, make_eat_policy(/*allow_eat_flag=*/true, joy), now());
    if (v.decision == services::StaminaDecision::LatchSuppressed ||
        v.decision == services::StaminaDecision::CooldownActive) {
        return false;
    }
    return v.hunger_zero || v.low_stamina_toast;
}

bool WoodcutHooks::try_safe_woodcut_eat(Image& cur, VirtualJoystick& joy) {
    if (!ctx_.food || cur.empty()) return false;
    auto& backoff = ctx_.food->bag_backoff();
    eat_service_.bag_backoff() = backoff;
    services::ServiceContext sctx = make_service_context();
    perception::FramePerception fp;
    fp.reset_for_frame(cur.view(), ++observe_frame_seq_);
    const services::GuardPolicy policy = make_eat_policy(cfg_.auto_eat, joy);
    const auto er = eat_service_.execute_eat(sctx, fp, policy, now(), /*force_attempt=*/false);
    backoff = eat_service_.bag_backoff();
    if (er.outcome == services::EatOutcome::AteRestored || er.outcome == services::EatOutcome::NotNeeded) {
        return capture_settled(cur, 0.10, /*require_change=*/false);
    }
    // 冷却退避或挥斧期间食物槽短暂隐藏超时（零错误、非 HUD 阻塞）：按暂缓续跑处理，严禁误判 Fatal 停机。
    if (er.outcome == services::EatOutcome::Deferred && !er.hud_pre_blocked) {
        petit::detail::emit_info(ctx_, "白线砍树暂缓本轮补食（" + er.message + "），继续挥斧流程");
        return capture_settled(cur, 0.08, /*require_change=*/false);
    }
    const std::string_view diag_code = er.diagnostics.code();
    std::string diag_msg = "白线砍树补食未确认";
    if (!diag_code.empty()) {
        diag_msg += " [" + std::string(diag_code) + "]";
    }
    if (!er.message.empty()) {
        diag_msg += "：" + er.message;
    }
    petit::detail::emit_warn(ctx_, diag_msg);
    return false;
}

bool WoodcutHooks::has_pickup_pill(const ImageView& frame) {
    return has_woodcut_pickup_pill(ctx_, frame, [this]() { return stopped(); });
}

std::optional<TrunkCandidate> WoodcutHooks::detect_trunk(const ImageView& frame,
                                                         const LineObservation& route,
                                                         bool close) const {
    const double factor = close ? 1.40 : 2.0;
    const double x = route.feet.x + (route.station.x - route.feet.x) * factor;
    const double y = route.feet.y + (route.station.y - route.feet.y) * factor;
    const Rect box{
        static_cast<int>(x - 78.0 * scale_),
        static_cast<int>(y - 230.0 * scale_),
        static_cast<int>(156.0 * scale_),
        static_cast<int>(289.0 * scale_),
    };
    const auto t = detect_3d_tree_trunk(frame, box, false);
    if (!t || std::abs(t->base_y - y) > 65.0 * scale_ || t->height < 36.0 * scale_ ||
        t->width > 88.0 * scale_ || t->height < t->width * 1.3) {
        return std::nullopt;
    }
    const double dx = t->cx - route.feet.x;
    const double dy = t->base_y - route.feet.y;
    if (dx * (route.station.x - route.feet.x) + dy * (route.station.y - route.feet.y) <= 0.0 ||
        std::hypot(dx, dy) > (close ? 155.0 : 222.0) * scale_) {
        return std::nullopt;
    }
    return t;
}

bool WoodcutHooks::interact_pill(Image& frame, VirtualJoystick& joy, bool shake) {
    return interact_woodcut_pill(
        ctx_,
        joy,
        frame,
        shake,
        [this]() { return stopped(); },
        [this](Image& f, double d, bool req) { return capture_settled(f, d, req); });
}

bool WoodcutHooks::ensure_axe_equipped(Image& frame, VirtualJoystick& joy) {
    return ensure_woodcut_axe_equipped(
        ctx_,
        joy,
        frame,
        [this]() { return stopped(); },
        [this](double s) { wait(s); },
        [this]() { return capture(); });
}

WoodcutHooks::HarvestOutcome WoodcutHooks::harvest(const LineObservation& route,
                                                   Image& frame,
                                                   VirtualJoystick& joy,
                                                   double cur_heading) {
    auto fatal = [&](std::string_view msg) {
        last_fatal_reason_ = std::string(msg);
        return HarvestOutcome::Fatal;
    };

    joy.release_all(TouchReleaseReason::Interact);
    if (!capture_settled(frame, 0.08, /*require_change=*/false)) {
        return fatal("停步后无法获取最新画面");
    }
    const auto check = observe_internal(frame.view(), cur_heading, /*returning=*/false);
    // 修复 [H-08]：停步惯性微滑导致 Follow -> End 时，只要复核到有效沙土站点（含双侧对称站点）即视为复核通过。
    const bool check_status_ok =
        (check.status == RouteStatus::Follow || check.status == RouteStatus::End);
    if (!check_status_ok || check.station_side == 0) {
        petit::detail::emit_info(ctx_, "白线砍树：停步复核未确认沙土站点，按误停跳过继续巡走");
        return HarvestOutcome::SkippedStation;
    }
    const bool ai_station_mode = (chop_tile_ai_ != nullptr && chop_tile_ai_->ready());
    if (!ai_station_mode && !detect_trunk(frame.view(), check, false)) {
        petit::detail::emit_info(ctx_, "白线砍树：站点外侧未见可砍树干，跳过该站点继续巡走");
        return HarvestOutcome::SkippedStation;
    }
    if (!ensure_axe_equipped(frame, joy)) {
        return fatal("请预先装备斧头并校准操作图标，未确认工具时不会挥斧");
    }

    const double approach =
        std::atan2(check.station.y - check.feet.y, check.station.x - check.feet.x);
    const double approach_dur =
        ai_station_mode ? 0.26 : (joy.is_multitouch() ? 0.125 : 0.18);
    const bool ok = !stopped() && joy.step_move(approach, 0.80, approach_dur, /*release_after=*/true);
    joy.release_all(TouchReleaseReason::Interact);
    if (!ok || !capture_settled(frame, 0.14, /*require_change=*/!ai_station_mode)) {
        return fatal("靠近树干后无画面回执");
    }
    if (cfg_.species_mode == "shake_then_chop" && !interact_pill(frame, joy, true)) {
        return fatal("摇树操作未确认");
    }

    bool hit = false;
    if (cfg_.chop_mode == "hold") {
        const auto init_trunk = detect_trunk(frame.view(), check, true);
        if ((!ai_station_mode && !init_trunk) || !route_axe_ready(ctx_, frame.view())) {
            return fatal("未能复核近处树干和斧头");
        }
        const Rect feedback_roi = init_trunk
                                      ? init_trunk->bbox
                                      : Rect{
                                            std::max(0, width_ / 2 - static_cast<int>(160.0 * scale_)),
                                            std::max(0, height_ / 2 - static_cast<int>(180.0 * scale_)),
                                            std::min(width_, static_cast<int>(320.0 * scale_)),
                                            std::min(height_, static_cast<int>(300.0 * scale_)),
                                        };

        HoldChopOptions hold_opts{};
        hold_opts.duration_s = cfg_.hold_chop_seconds;
        hold_opts.auto_eat = cfg_.auto_eat;

        HoldChopCallbacks hold_cb{};
        hold_cb.is_stopped = [this]() { return stopped(); };
        hold_cb.capture_frame = [this]() { return capture(); };
        hold_cb.has_trunk = [this, &check, ai_station_mode](const ImageView& view) {
            return ai_station_mode ? true : detect_trunk(view, check, true).has_value();
        };
        hold_cb.has_pickup_pill = [this](const ImageView& view) { return has_pickup_pill(view); };
        hold_cb.is_axe_ready = [this](const ImageView& view) { return route_axe_ready(ctx_, view); };
        hold_cb.has_hit_feedback = [feedback_roi](const ImageView& before, const ImageView& after) {
            return detect_chop_hit_feedback(before, after, feedback_roi, false).hit;
        };
        hold_cb.is_low_stamina = [this, &joy](const ImageView& view) { return is_low_stamina_now(view, joy); };
        hold_cb.try_auto_eat = [this, &joy](Image& cur) { return try_safe_woodcut_eat(cur, joy); };
        hold_cb.is_bag_full = [this](const ImageView& view) { return is_bag_or_tool_stopped(view); };

        const auto hr = run_woodcut_hold_chop(ctx_, joy, frame, hold_opts, hold_cb);
        if (!hr.ok()) {
            return fatal(hr.reason.empty() ? "长按挥斧中止" : hr.reason);
        }
        hit = hr.hit_confirmed;
    } else {
        for (int i = 0; i < cfg_.hits_per_tree && !stopped(); ++i) {
            if (is_low_stamina_now(frame.view(), joy)) {
                if (!cfg_.auto_eat || stopped()) {
                    return fatal("体力不足，已停手");
                }
                if (!try_safe_woodcut_eat(frame, joy)) {
                    return fatal("补食未确认，已停手");
                }
            }
            const auto t = detect_trunk(frame.view(), check, true);
            if (!t && hit) break;
            if (!t || !route_axe_ready(ctx_, frame.view())) {
                return fatal("未能复核近处树干和斧头");
            }
            const bool had_pickup_before = has_pickup_pill(frame.view());
            if (stopped() || !joy.tap_slot("cast_button", 0.09, false)) {
                return fatal("挥斧触控未受理");
            }
            Image before = frame.clone();
            if (!capture_settled(frame, 0.42, /*require_change=*/true)) {
                return fatal("挥斧后画面无更新");
            }
            if (is_bag_or_tool_stopped(frame.view())) {
                return fatal("背包已满或工具耐久耗尽");
            }
            const auto feedback = detect_chop_hit_feedback(before.view(), frame.view(), t->bbox, false);
            const bool new_pickup_appeared = !had_pickup_before && has_pickup_pill(frame.view());
            if (!feedback.hit && !new_pickup_appeared) {
                return fatal("树干未响应，停止补砍");
            }
            hit = true;
            // 挥斧冷却窗口无需强制要求站立帧再次发生画面抖动，避免多斧连砍在低波动画面假失败。
            if (i + 1 < cfg_.hits_per_tree && !capture_settled(frame, 0.32, /*require_change=*/false)) {
                return fatal("未确认下一次挥斧窗口");
            }
        }
    }

    if (stopped()) {
        return fatal("到达时限或显示区域改变");
    }
    if (!hit) {
        return fatal("未能确认命中");
    }

    if (cfg_.auto_pickup) {
        if (!interact_pill(frame, joy, false)) {
            return fatal("拾取未确认");
        }
        // 树干已倒下时向前轻迈一小步拾取散落前方的木头/果实，拾取后反向退回一小步贴近白线，避免单宽土路连续外移脱线。
        if (!stopped() && ctx_.ocr && route.status != RouteStatus::End &&
            !detect_trunk(frame.view(), check, true)) {
            const double pickup_step_s = joy.is_multitouch() ? 0.09 : 0.12;
            const bool step_ok = joy.step_move(approach, 0.55, pickup_step_s, /*release_after=*/true);
            joy.release_all(TouchReleaseReason::Interact);
            if (step_ok) {
                const bool settled = capture_settled(frame, 0.12, /*require_change=*/false);
                if (settled && !interact_pill(frame, joy, false)) {
                    return fatal("前移拾取未确认");
                }
                if (!stopped()) {
                    const double retreat = common::wrap_rad_pi(approach + kPi);
                    (void)joy.step_move(retreat, 0.55, pickup_step_s, /*release_after=*/true);
                    joy.release_all(TouchReleaseReason::Interact);
                    wait(0.08);
                }
            }
        }
    }
    // AI 模式下侧步进站踩砖挥斧后，主动反向退回白线中心，防止连续外移脱线。
    if (ai_station_mode && !stopped()) {
        const double retreat = common::wrap_rad_pi(approach + kPi);
        (void)joy.step_move(retreat, 0.78, std::clamp(approach_dur * 0.90, 0.16, 0.28), /*release_after=*/true);
        joy.release_all(TouchReleaseReason::Interact);
        wait(0.10);
    }
    return HarvestOutcome::Done;
}

} // namespace petit::nav

namespace petit {

bool run_auto_woodcutting(TaskContext& ctx) {
    return run_auto_woodcutting(ctx, nav::AutoWoodcuttingConfig{});
}

bool run_auto_woodcutting(TaskContext& ctx, const nav::AutoWoodcuttingConfig& cfg) {
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) {
        return false;
    }
    if (!cfg.valid || cfg.hits_per_tree < 1 || cfg.hits_per_tree > 8 || cfg.max_trees < 0 ||
        !std::isfinite(cfg.max_total_minutes) || !std::isfinite(cfg.nav_timeout_per_tree_s)) {
        detail::emit_err(ctx, "白线砍树参数无效，请检查日照设置与次数");
        return false;
    }
    if (cfg.species_mode != "all" && cfg.species_mode != "shake_then_chop") {
        detail::emit_err(ctx, "白线不区分树种，不会把仅摇果或限定树种改为全部砍伐。请检查旧计划。");
        return false;
    }
    if (cfg.route_style != "white_line" && cfg.route_style != "low_angle_backward" &&
        cfg.route_style != "orchard_select") {
        detail::emit_err(ctx, "白线砍树巡线方案无效（仅支持 white_line、low_angle_backward 或 orchard_select）");
        return false;
    }
    if (!is_valid_low_angle_pitch_u(cfg.low_angle_pitch_u)) {
        detail::emit_err(ctx, "白线砍树低俯角俯仰参数无效（需为 0.0 保持手动或 0.15~0.95）");
        return false;
    }
    if (cfg.line_detector != "cv" && cfg.line_detector != "ai") {
        detail::emit_err(ctx, "白线砍树白线检测后端无效（仅支持 cv 或 ai）");
        return false;
    }
    if ((cfg.chop_mode != "tap" && cfg.chop_mode != "hold") ||
        !nav::is_valid_hold_chop_seconds(cfg.hold_chop_seconds)) {
        detail::emit_err(ctx, "白线砍树挥斧模式或长按时长无效（时长需在 1.0~15.0 秒）");
        return false;
    }

    if (cfg.route_style == "orchard_select") {
        return nav::run_woodcut_orchard_route(ctx, cfg);
    }
    if (cfg.route_style == "low_angle_backward") {
        return nav::run_woodcut_low_angle_route(ctx, cfg);
    }
    if (cfg.route_style == "white_line" && cfg.line_walk == "side") {
        return nav::run_woodcut_side_route(ctx, cfg);
    }

    const bool want_ai_line = (cfg.line_detector == "ai");
    const InlandSegmenterAI* inland_ai =
        (want_ai_line && ctx.coastal_ai != nullptr)
            ? ctx.coastal_ai->resolve_inland_segmenter("v7", ctx.resolver)
            : nullptr;
    const ChopTileSegmenterAI* chop_tile_ai = nullptr;
    if (want_ai_line && ctx.coastal_ai != nullptr) {
        std::vector<std::string> tile_warnings;
        std::string tile_file;
        chop_tile_ai = ctx.coastal_ai->resolve_chop_tile_segmenter(ctx.resolver, &tile_warnings, &tile_file);
        if (chop_tile_ai != nullptr) {
            detail::emit_info(
                ctx, "白线砍树：已启用砍树点 AI 语义分割模型（" + tile_file + "），支持树冠遮挡半块砖两帧复核进站。");
        } else {
            detail::emit_warn(
                ctx, "白线砍树：砍树点 AI 语义分割模型未就绪，砍树点识别自动回退传统颜色规则。");
        }
    }
    if (want_ai_line && inland_ai != nullptr) {
        detail::emit_info(
            ctx, "白线砍树（AI 增强模式）：复用 4 类 inland_seg 识别白线与耕土，结合砍树点 AI 模型停步。不开地图，不写旧岛屿进度。");
    } else {
        if (want_ai_line) {
            detail::emit_warn(
                ctx, "白线砍树：已选 AI 白线但 inland_seg 模型未就绪，自动回退传统 CV 白线检测。");
        }
        detail::emit_info(
            ctx, "白线砍树：从路线起点向前，靠原始沙土站点停步。不开地图，不写旧岛屿进度。");
    }
    detail::emit_woodcutting_progress(ctx, 0, "confirmed");

    nav::WoodcutHooks hooks(ctx, cfg, inland_ai, chop_tile_ai);

    const bool live_runtime = (ctx.resolver != nullptr || ctx.coastal_ai != nullptr);
    nav::WhiteLineNavConfig nav_cfg{};
    nav_cfg.task_label = "白线砍树";
    nav_cfg.line_detector = cfg.line_detector;
    nav_cfg.dead_end_mode = "stop";
    nav_cfg.auto_lock_pitch = true;
    nav_cfg.auto_jump = cfg.auto_jump;
    nav_cfg.wood_stations = true;
    nav_cfg.continuous_cruise = false;
    nav_cfg.complete_on_timeout = cfg.custom_stop;
    nav_cfg.use_stall_guard = false;
    nav_cfg.use_route_step_primitive = true;
    nav_cfg.allow_corner_turns = live_runtime;
    nav_cfg.max_unchanged_frames = 3;
    nav_cfg.post_step_wait_s = 0.10;
    nav_cfg.server_minute = hooks.server_minute();
    nav_cfg.sunrise = cfg.sunrise;
    nav_cfg.sunset = cfg.sunset;
    nav_cfg.max_total_minutes = cfg.effective_max_total_minutes();
    nav_cfg.max_steps = 0; // 由 WoodcutHooks 统一按 trip_steps（含脱线/回线步）执行步数与无树预算保护
    nav_cfg.straight_steer_clamp_deg = 0.0;
    nav_cfg.hot_reload_path.clear();

    nav::WhiteLineNavigator navigator(ctx, nav_cfg, &hooks);
    const nav::WhiteLineRunStats stats = navigator.run();
    if (!stats.completed) {
        return false;
    }
    if (ctx.should_stop()) {
        return false;
    }
    detail::emit_ok(
        ctx,
        "白线砍树：" + stats.reason + "，完成 " + std::to_string(hooks.done_count()) + " 棵");
    return true;
}

} // namespace petit
