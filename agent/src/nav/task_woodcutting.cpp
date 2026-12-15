#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>
#include <string>

#include "../task_internal.hpp"
#include "petit/axe_probe.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/woodcutting_vision.hpp"
#include "petit/network_recovery.hpp"

namespace petit {
namespace {

using Config = nav::AutoWoodcuttingConfig;
constexpr double kPi = std::numbers::pi;
constexpr int kMaxUnchangedFrames = 3;
// 低纹理土路 VO 返回 Unknown 时，只要帧已真实刷新且白线连续可跟进，允许按白线位移与有界步数兜底 ([H-05])。
constexpr int kMaxLowTextureFallbackSteps = 8;

class WoodRun {
public:
    WoodRun(TaskContext& c, const Config& config)
        : ctx(c),
          cfg(config),
          joy(*c.touch, *c.mapper, *c.clock),
          safe(c.mapper->safe_rect()),
          width(c.mapper->frame_width()),
          height(c.mapper->frame_height()),
          scale(safe.h / 720.0),
          deadline(now() + 60.0 * cfg.max_total_minutes),
          station_deadline(now() + cfg.nav_timeout_per_tree_s) {
        joy.set_external_stop_probe([this] { return stopped(); });
    }

    bool run() {
        const bool want_ai_line = (cfg.line_detector == "ai");
        inland_ai = (want_ai_line && ctx.coastal_ai != nullptr && ctx.coastal_ai->inland_seg.ready())
                        ? &ctx.coastal_ai->inland_seg
                        : nullptr;
        if (want_ai_line && inland_ai != nullptr) {
            detail::emit_info(
                ctx, "白线砍树（AI 白线模式）：复用 4 类 inland_seg 识别白线与耕土，靠原始沙土站点停步。不开地图，不写旧岛屿进度。");
        } else {
            if (want_ai_line) {
                detail::emit_warn(
                    ctx, "白线砍树：已选 AI 白线但 inland_seg 模型未就绪，自动回退传统 CV 白线检测。");
            }
            detail::emit_info(
                ctx, "白线砍树：从路线起点向前，靠原始沙土站点停步。不开地图，不写旧岛屿进度。");
        }
        Image previous;
        int unchanged = 0;
        int low_texture_steps = 0;
        int lost = 0;
        int still = 0;
        int clear_steps = 0;
        double still_since = 0.0;
        double total_turn = 0.0;
        bool leaving = false;
        bool moved = false;
        bool has_prev_route = false;
        Point prev_nearest{};
        double prev_heading = heading;

        while (!stopped()) {
            if (now() >= station_deadline) {
                return fail("寻找下一站超时，已停止移动");
            }
            Image frame = capture();
            if (frame.empty()) {
                return fail("截图失败或显示区域已改变");
            }
            if (const auto nr = net_guard_.check_throttled(
                    ctx, frame.view(), &joy, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
                !nr.ok_to_continue()) {
                return false;
            } else if (nr.recovered()) {
                previous = {};
                unchanged = 0;
                lost = 0;
                still = 0;
                continue;
            }
            bool pending_low_texture_verify = false;
            if (!previous.empty()) {
                const auto motion = route_motion_detail(previous.view(), frame.view());
                if (!motion.frame_changed) {
                    // 缓存/静止帧：保持移动前帧作为基准，不重复推杆。
                    still = 0;
                    if (++unchanged >= kMaxUnchangedFrames) {
                        const auto nr = net_guard_.check_and_recover(
                            ctx, frame.view(), &joy, /*require_visual_hint=*/false);
                        if (!nr.ok_to_continue()) {
                            return false;
                        }
                        if (nr.recovered()) {
                            previous = {};
                            unchanged = 0;
                            lost = 0;
                            still = 0;
                            continue;
                        }
                        return fail("移动后无法确认画面更新，已停止推杆");
                    }
                    wait(0.12);
                    continue;
                }
                unchanged = 0;
                if (motion.status == RouteMotionStatus::Unknown && motion.low_texture_vo) {
                    // 画面已变但低纹理土路 VO 不可信：先观察白线连续性，再决定是否按白线兜底续走 ([H-05])。
                    still = 0;
                    pending_low_texture_verify = true;
                } else if (motion.status == RouteMotionStatus::NoProgress) {
                    low_texture_steps = 0;
                    if (++still == 1) still_since = now();
                    if (still >= 3 && now() - still_since >= 2.5) {
                        return fail("连续移动后确认受阻");
                    }
                    previous = {};
                } else {
                    still = 0;
                    low_texture_steps = 0;
                    previous = {};
                }
            }

            const auto route = observe(frame.view(), leaving);
            if (route.status != RouteStatus::Follow &&
                !(route.status == RouteStatus::End && route.station_side && !leaving)) {
                still = 0;
                if (++lost < 3) {
                    wait(0.14);
                    continue;
                }
                if (const auto nr = net_guard_.check_and_recover(
                        ctx, frame.view(), &joy, /*require_visual_hint=*/false);
                    !nr.ok_to_continue()) {
                    return false;
                } else if (nr.recovered()) {
                    previous = {};
                    unchanged = 0;
                    lost = 0;
                    still = 0;
                    continue;
                }
                if (route.status == RouteStatus::End && moved) {
                    return done > 0 ? complete("已到开放路线尽头")
                                    : fail("已到尽头，未确认任何砍树站点");
                }
                return fail(route.status == RouteStatus::Ambiguous
                                ? "白线分叉或两侧站点有歧义"
                                : "无法确认脚下白线，请站在单宽土路起点并对准前方");
            }
            lost = 0;

            if (pending_low_texture_verify) {
                const bool route_progressed =
                    route.station_side != 0 ||
                    (has_prev_route &&
                     (std::hypot(route.nearest.x - prev_nearest.x, route.nearest.y - prev_nearest.y) >= 2.0 * scale ||
                      std::abs(std::remainder(route.heading - prev_heading, 2.0 * kPi)) >= 0.03));
                if (route_progressed) {
                    low_texture_steps = 0;
                } else if (++low_texture_steps > kMaxLowTextureFallbackSteps) {
                    return fail("低纹理路段连续移动未确认进展，已停止推杆");
                }
                previous = {};
            }

            if (leaving) {
                // 每次采收后必须重新经过普通白线再允许识别下一站，防止相邻沙土重复砍伐。
                if (route.station_side ||
                    std::hypot(route.nearest.x - route.feet.x, route.nearest.y - route.feet.y) > 22.0 * scale) {
                    clear_steps = 0;
                } else if (++clear_steps >= 2) {
                    leaving = false;
                }
            }

            if (route.station_side && !leaving) {
                still = 0;
                low_texture_steps = 0;
                if (!harvest(route, frame)) return false;
                ++done;
                detail::emit_info(ctx, "站点命中已确认，本次完成 " + std::to_string(done) + " 棵");
                if (cfg.max_trees > 0 && done >= cfg.max_trees) {
                    return complete("已达到采集上限");
                }
                if (route.status == RouteStatus::End) {
                    return complete("已完成开放路线末站");
                }
                station_deadline = now() + cfg.nav_timeout_per_tree_s;
                leaving = true;
                clear_steps = 0;
                has_prev_route = false;
                continue;
            }

            total_turn += std::remainder(route.heading - heading, 2.0 * kPi);
            if (std::abs(total_turn) > 1.96 * kPi) {
                return fail("路线疑似成环，防止重复采集");
            }
            if (stopped() || !route_step(ctx, joy, route)) {
                return fail("移动触控未完成");
            }
            // 修复 [H-05]：推杆结束后补齐 >= 0.10s 画面结算等待，避免紧贴抬指截到移动前缓存帧。
            wait(0.10);
            prev_nearest = route.nearest;
            prev_heading = route.heading;
            has_prev_route = true;
            heading = route.heading;
            moved = true;
            previous = std::move(frame);
        }
        return fail("运行时间已到");
    }

private:
    double now() const { return ctx.clock->now_s(); }
    bool stopped() const {
        return ctx.should_stop() || now() >= deadline || ctx.mapper->safe_rect() != safe ||
               ctx.mapper->frame_width() != width || ctx.mapper->frame_height() != height;
    }
    bool fail(std::string_view what) {
        if (!ctx.should_stop()) detail::emit_err(ctx, "白线砍树：" + std::string(what));
        return false;
    }
    bool complete(const std::string& reason) {
        if (ctx.should_stop()) return false;
        detail::emit_ok(ctx, "白线砍树：" + reason + "，完成 " + std::to_string(done) + " 棵");
        return true;
    }
    void wait(double duration) {
        for (double left = duration; left > 1e-5 && !stopped(); left -= 0.05) {
            ctx.clock->sleep_s(std::min(0.05, left));
        }
    }
    Image capture() {
        if (stopped()) return {};
        auto f = ctx.frames->capture();
        if (!f.ok() || stopped() || f.value.width() != width || f.value.height() != height ||
            f.value.channels() < 3) {
            return {};
        }
        return std::move(f.value);
    }
    LineObservation observe(const ImageView& frame, bool returning = false) {
        const int minute = cfg.now_epoch_sec_override > 0
                               ? static_cast<int>(((cfg.now_epoch_sec_override / 60 + 480) % 1440 + 1440) % 1440)
                               : -1;
        if (inland_ai != nullptr) {
            if (auto seg = inland_ai->segment(frame, frame.width(), frame.height());
                seg.has_value() && !seg->white_line_mask.empty()) {
                return observe_route(frame,
                                     *ctx.mapper,
                                     heading,
                                     "white_line",
                                     {},
                                     minute,
                                     cfg.sunrise,
                                     cfg.sunset,
                                     true,
                                     returning,
                                     seg->white_line_mask.view(),
                                     seg->water_mask_small.view(),
                                     seg->soil_mask.view(),
                                     /*prefer_neural_white_line=*/true);
            }
        }
        return observe_route(frame,
                             *ctx.mapper,
                             heading,
                             "white_line",
                             {},
                             minute,
                             cfg.sunrise,
                             cfg.sunset,
                             true,
                             returning);
    }
    bool refresh(Image& frame, double delay) {
        wait(delay);
        for (int i = 0; i < 3 && !stopped(); ++i) {
            auto next = capture();
            if (next.empty()) return false;
            if (route_frame_changed(frame.view(), next.view())) {
                frame = std::move(next);
                return true;
            }
            wait(0.10);
        }
        return false;
    }

    std::optional<nav::TrunkCandidate> trunk(const ImageView& f,
                                             const LineObservation& r,
                                             bool close) {
        const double factor = close ? 1.40 : 2.0;
        const double x = r.feet.x + (r.station.x - r.feet.x) * factor;
        const double y = r.feet.y + (r.station.y - r.feet.y) * factor;
        const Rect box{
            static_cast<int>(x - 78.0 * scale),
            static_cast<int>(y - 230.0 * scale),
            static_cast<int>(156.0 * scale),
            static_cast<int>(289.0 * scale),
        };
        const auto t = nav::detect_3d_tree_trunk(f, box, false);
        if (!t || std::abs(t->base_y - y) > 65.0 * scale || t->height < 36.0 * scale ||
            t->width > 88.0 * scale || t->height < t->width * 1.3) {
            return std::nullopt;
        }
        const double dx = t->cx - r.feet.x;
        const double dy = t->base_y - r.feet.y;
        if (dx * (r.station.x - r.feet.x) + dy * (r.station.y - r.feet.y) <= 0.0 ||
            std::hypot(dx, dy) > (close ? 155.0 : 222.0) * scale) {
            return std::nullopt;
        }
        return t;
    }

    bool interact(Image& frame, bool shake) {
        if (!ctx.ocr) return true;
        for (int i = 0; i < (shake ? 1 : 4) && !stopped(); ++i) {
            bool clicked = false;
            for (const Rect& box :
                 PickupDetector::detect_dark_interact_pills(frame.view(), *ctx.mapper)) {
                const auto hits = detail::ocr_roi(ctx, frame.view(), box);
                if (detail::find_ocr_any(hits, {"雪球"}) ||
                    !detail::find_ocr_any(hits, {shake ? "摇树" : "拾取"})) {
                    continue;
                }
                if (stopped() || !joy.tap_action(box.center(), 0.05, false) ||
                    !refresh(frame, 0.36)) {
                    return false;
                }
                clicked = true;
                break;
            }
            if (!clicked) break;
        }
        return !stopped();
    }

    bool harvest(const LineObservation& r, Image& frame) {
        joy.release_all(TouchReleaseReason::Interact);
        if (!refresh(frame, 0.12)) {
            return fail("停步后无法确认画面更新");
        }
        const auto check = observe(frame.view());
        // 修复 [H-08]：停步惯性微滑导致 Follow -> End 时，只要同侧站点一致仍视为复核通过。
        const bool check_status_ok =
            (check.status == RouteStatus::Follow || check.status == RouteStatus::End);
        if (!check_status_ok || check.station_side != r.station_side) {
            return fail("复核沙土站点失败");
        }
        if (!trunk(frame.view(), check, false)) {
            return fail("站点外侧未确认树干");
        }
        if (!route_axe_ready(ctx, frame.view())) {
            return fail("请预先装备斧头并校准操作图标，未确认工具时不会挥斧");
        }

        const double approach =
            std::atan2(check.station.y - check.feet.y, check.station.x - check.feet.x);
        const bool ok =
            !stopped() && joy.step_move(approach, 0.78, joy.is_multitouch() ? 0.125 : 0.18, true);
        joy.release_all(TouchReleaseReason::Interact);
        if (!ok || !refresh(frame, 0.16)) {
            return fail("靠近树干后无画面回执");
        }
        if (cfg.species_mode == "shake_then_chop" && !interact(frame, true)) {
            return fail("摇树操作未确认");
        }

        bool hit = false;
        for (int i = 0; i < cfg.hits_per_tree && !stopped(); ++i) {
            if (ctx.food) {
                const auto fs = ctx.food->inspect(frame.view(), *ctx.mapper);
                if (fs.hunger_zero || fs.low_stamina_toast) {
                    if (!cfg.auto_eat || stopped()) return fail("体力不足，已停手");
                    const auto eat = run_auto_eat(ctx, AutoEatConfig{}, true);
                    if ((eat.outcome != EatOutcome::AteRestored &&
                         eat.outcome != EatOutcome::NotNeeded) ||
                        !refresh(frame, 0.10)) {
                        return fail("补食未确认，已停手");
                    }
                }
            }
            const auto t = trunk(frame.view(), check, true);
            if (!t && hit) break;
            if (!t || !route_axe_ready(ctx, frame.view())) {
                return fail("未能复核近处树干和斧头");
            }
            if (stopped() || !joy.tap_slot("cast_button", 0.09, false)) {
                return fail("挥斧触控未受理");
            }
            Image before = frame.clone();
            if (!refresh(frame, 0.46)) {
                return fail("挥斧后画面无更新");
            }
            if (ctx.ocr && detail::find_ocr_roi(ctx,
                                                frame.view(),
                                                ctx.mapper->roi("center_toast"),
                                                {"背包已满", "背包空间不足", "行囊已满"})) {
                return fail("背包已满");
            }
            const auto feedback =
                nav::detect_chop_hit_feedback(before.view(), frame.view(), t->bbox, false);
            if (!feedback.hit) {
                return fail("树干未响应，停止补砍");
            }
            hit = true;
            if (i + 1 < cfg.hits_per_tree && !refresh(frame, 0.44)) {
                return fail("未确认下一次挥斧窗口");
            }
        }
        if (stopped()) return fail("到达时限或显示区域改变");
        if (!hit) return fail("未能确认命中");
        return interact(frame, false) || fail("拾取未确认");
    }

    TaskContext& ctx;
    const Config& cfg;
    VirtualJoystick joy;
    Rect safe;
    int width;
    int height;
    double scale;
    double deadline;
    double station_deadline;
    double heading = -kPi / 2.0;
    int done = 0;
    const InlandSegmenterAI* inland_ai = nullptr;
    NetworkReconnectGuard net_guard_{};
};

} // namespace

bool run_auto_woodcutting(TaskContext& ctx) {
    return run_auto_woodcutting(ctx, Config{});
}

bool run_auto_woodcutting(TaskContext& ctx, const Config& cfg) {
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
    if (cfg.line_detector != "cv" && cfg.line_detector != "ai") {
        detail::emit_err(ctx, "白线砍树白线检测后端无效（仅支持 cv 或 ai）");
        return false;
    }
    return WoodRun(ctx, cfg).run();
}

} // namespace petit
