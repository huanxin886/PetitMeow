#include "petit/services/eat_service.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/input/touch_actions.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/food_vision.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"

namespace petit::services {

namespace {

struct DetectedOvereatModal {
    bool detected = false;
    std::optional<Point> cancel_pt;
};

struct DetectedMiracleModal {
    bool detected = false;
    std::optional<Point> confirm_pt;
};

DetectedOvereatModal detect_overeat_modal(const ServiceContext& ctx,
                                          perception::FramePerception& fp,
                                          bool fast_small_roi_only = false) {
    DetectedOvereatModal out{};
    if (!ctx.ocr.valid() || ctx.mapper == nullptr || !fp.has_frame()) {
        return out;
    }
    const perception::UiLexicon& lex = ctx.active_lexicon();
    std::vector<std::string> texts;
    auto scan = [&](const Rect& roi) {
        const auto res = fp.get_ocr_roi(ctx.ocr, roi);
        if (!res.ok()) return;
        for (const auto& h : res.value) {
            if (h.text.empty()) continue;
            texts.push_back(h.text);
            if (!out.cancel_pt.has_value() && !h.box.empty() &&
                lex.is_overeat_cancel(h.text) && !lex.is_overeat_continue({h.text})) {
                out.cancel_pt = h.box.center();
            }
        }
    };
    // 首扫直接用 is_overeat_confirm 覆盖全部过饱/重复食用提示词，不局限于 is_overeat_continue。
    scan(ctx.mapper->roi("overeat_choice"));
    bool confirmed = lex.is_overeat_confirm(texts);
    if (!confirmed && !fast_small_roi_only) {
        scan(ctx.mapper->bottom_anchored_roi("bubble_interior", 0));
        confirmed = lex.is_overeat_confirm(texts);
    }
    if (!confirmed && !fast_small_roi_only) {
        const double sx = static_cast<double>(fp.frame().width()) / 1280.0;
        const double sy = static_cast<double>(fp.frame().height()) / 720.0;
        scan({static_cast<int>(std::lround(220.0 * sx)), static_cast<int>(std::lround(140.0 * sy)),
              static_cast<int>(std::lround(840.0 * sx)), static_cast<int>(std::lround(440.0 * sy))});
        confirmed = lex.is_overeat_confirm(texts);
    }
    out.detected = confirmed;
    return out;
}

DetectedMiracleModal detect_miracle_modal(const ServiceContext& ctx,
                                          perception::FramePerception& fp,
                                          bool fast_small_roi_only = false) {
    DetectedMiracleModal out{};
    if (!ctx.ocr.valid() || ctx.mapper == nullptr || !fp.has_frame()) {
        return out;
    }
    const ImageView fv = fp.frame();
    const Rect mroi =
        ctx.mapper->map_roi(RoiSpec{Anchor::Center, -380.0, -160.0, 760.0, 380.0}).clamped(fv.width(), fv.height());
    std::vector<std::string> texts;
    auto collect = [&](const Rect& r) {
        const auto res = fp.get_ocr_roi(ctx.ocr, r);
        if (!res.ok()) return;
        for (const auto& h : res.value) {
            if (h.text.empty()) continue;
            texts.push_back(h.text);
            if (!out.confirm_pt.has_value() && is_miracle_confirm_button_text(h.text) && !h.box.empty()) {
                out.confirm_pt = h.box.center();
            }
        }
    };
    collect(ctx.mapper->roi("overeat_choice"));
    if (!fast_small_roi_only) {
        collect(mroi);
    }
    out.detected = is_miracle_food_confirm_texts(texts);
    return out;
}

bool points_near(Point a, Point b, int tol_px) noexcept {
    return std::abs(a.x - b.x) <= tol_px && std::abs(a.y - b.y) <= tol_px;
}

bool click_modal_target_with_retry(ServiceContext& ctx, Point target) {
    if (ctx.touch == nullptr) return false;
    if (ctx.touch->click(target.x, target.y)) return true;
    if (!ctx.clock.valid()) return false;
    ctx.touch->release_all();
    (void)common::sleep_interruptible(&ctx.clock, 0.10, [&ctx]() { return ctx.should_stop(); });
    return !ctx.should_stop() && ctx.touch->click(target.x, target.y);
}

} // namespace

bool AutoEatService::dismiss_portable_food_bag_step(ServiceContext& ctx,
                                                    const GuardPolicy& policy,
                                                    const FoodBagHit& bag_hit,
                                                    int attempt_index) const {
    if (ctx.touch == nullptr || ctx.mapper == nullptr) return false;
    ctx.touch->release_all();
    if (attempt_index <= 1) {
        const Point close_pt = (bag_hit.close_pt.x > 0 || bag_hit.close_pt.y > 0)
                                   ? bag_hit.close_pt
                                   : ctx.mapper->point("close_button");
        const bool sent = ctx.touch->click(close_pt.x, close_pt.y);
        ctx.emit_warn("进食预检发现便携餐食包/背包处于打开状态，第 1 次点击 X (" +
                      std::to_string(close_pt.x) + "," + std::to_string(close_pt.y) + ") " +
                      std::string(sent ? "已发送" : "失败"));
        return sent;
    }
    if (attempt_index == 2) {
        const Point alt_pt = ctx.mapper->map_point({Anchor::TopRight, -66.0, 35.0});
        const bool sent = ctx.touch->click(alt_pt.x, alt_pt.y);
        ctx.emit_warn("进食预检背包仍未关闭，第 2 次点击高位 X (" +
                      std::to_string(alt_pt.x) + "," + std::to_string(alt_pt.y) + ") " +
                      std::string(sent ? "已发送" : "失败"));
        return sent;
    }
    if (!policy.allow_back_key) {
        ctx.emit_warn("进食预检背包两次点击 X 仍未关闭，策略禁止 BACK 键兜底");
        return false;
    }
    const bool back_sent = ctx.touch->click_key(common::kAndroidKeyBack);
    ctx.emit_warn("进食预检背包两次点击 X 仍未关闭，尝试 BACK 键兜底 " +
                  std::string(back_sent ? "已发送" : "未支持/失败"));
    return back_sent;
}

PreEatGuardResult AutoEatService::wait_pre_eat_ready(ServiceContext& ctx,
                                                     const GuardPolicy& policy,
                                                     const PreEatGuardOptions& opts) {
    PreEatGuardResult out{};
    if (ctx.touch == nullptr || !ctx.clock.valid() || !ctx.capture_frame || ctx.mapper == nullptr) {
        out.capture_failed = true;
        out.error_code = ErrorCode::EnvRuntimeUnavailable;
        out.message = "进食前置守卫缺少必要依赖";
        return out;
    }

    policy.prepare_touch_safely(ctx.touch);
    ctx.touch->release_all();

    const double deadline = ctx.clock.now_s() + std::max(0.0, opts.timeout_s);
    const double poll_step = std::clamp(config_.poll_interval_s, 0.10, 0.20);
    double last_bag_close_t = -1e9;
    int stalled = 0;

    for (int iter = 0; iter < 256 && !ctx.should_stop(); ++iter) {
        perception::FramePerception probe_fp;
        auto cap = ctx.capture_into_perception(probe_fp);
        if (!cap.ok()) {
            out.capture_failed = true;
            out.error_code = cap.code;
            out.message = cap.error;
            return out;
        }
        if (is_pre_eat_hud_ready(ctx, probe_fp, policy)) {
            if (opts.settle_s > 0.0) {
                if (!common::sleep_interruptible(&ctx.clock, opts.settle_s, [&ctx]() { return ctx.should_stop(); })) {
                    out.stopped = true;
                    out.error_code = ErrorCode::TaskCancelled;
                    out.message = "已手动停止补食";
                    return out;
                }
                perception::FramePerception rechk_fp;
                auto rechk = ctx.capture_into_perception(rechk_fp);
                if (!rechk.ok()) {
                    out.capture_failed = true;
                    out.error_code = rechk.code;
                    out.message = rechk.error;
                    return out;
                }
                if (is_pre_eat_hud_ready(ctx, rechk_fp, policy)) {
                    out.hud_ready = true;
                    out.ready_frame = std::move(rechk.value);
                    return out;
                }
            } else {
                out.hud_ready = true;
                out.ready_frame = std::move(cap.value);
                return out;
            }
        } else if (opts.close_portable_bag_before_eat) {
            const FoodBagHit pre_bag = detect_bag_open(ctx, cap.value.view());
            if (pre_bag.is_any_bag_open()) {
                const double now_t = ctx.clock.now_s();
                if (out.bag_close_attempts < 3 && (now_t - last_bag_close_t) >= 0.65) {
                    ++out.bag_close_attempts;
                    last_bag_close_t = now_t;
                    (void)dismiss_portable_food_bag_step(ctx, policy, pre_bag, out.bag_close_attempts);
                }
            } else if (opts.dismiss_overeat_before_eat) {
                const auto ov_st = dismiss_overeat_confirm_checked(ctx, probe_fp, policy);
                if (ov_st == EatModalActionStatus::DismissedVerified) {
                    out.overeat_dismissed = true;
                    out.message = "进食前清理过饱确认弹窗";
                    return out;
                }
                if (ov_st == EatModalActionStatus::StillOpenFailed) {
                    out.error_code = ErrorCode::GuardEatBlocked;
                    out.message = "进食前过饱确认弹窗多次尝试仍未关闭，停止盲点";
                    return out;
                }
            }
        } else if (opts.dismiss_overeat_before_eat) {
            const auto ov_st = dismiss_overeat_confirm_checked(ctx, probe_fp, policy);
            if (ov_st == EatModalActionStatus::DismissedVerified) {
                out.overeat_dismissed = true;
                out.message = "进食前清理过饱确认弹窗";
                return out;
            }
            if (ov_st == EatModalActionStatus::StillOpenFailed) {
                out.error_code = ErrorCode::GuardEatBlocked;
                out.message = "进食前过饱确认弹窗多次尝试仍未关闭，停止盲点";
                return out;
            }
        }

        const double t0 = ctx.clock.now_s();
        const double rem = deadline - t0;
        if (!std::isfinite(rem) || rem <= 1e-6) {
            break;
        }
        if (!common::sleep_interruptible(&ctx.clock, std::min(poll_step, rem),
                                         [&ctx]() { return ctx.should_stop(); })) {
            out.stopped = true;
            out.error_code = ErrorCode::TaskCancelled;
            out.message = "已手动停止补食";
            return out;
        }
        if ((ctx.clock.now_s() - t0) <= 1e-6 && ++stalled >= 3) {
            break;
        }
    }

    if (ctx.should_stop()) {
        out.stopped = true;
        out.error_code = ErrorCode::TaskCancelled;
        out.message = "已手动停止补食";
    } else if (!out.hud_ready) {
        out.message = "进食前等待空闲 HUD 超时";
    }
    return out;
}

AutoEatExecutionResult AutoEatService::execute_eat_guarded(ServiceContext& ctx,
                                                           perception::FramePerception& fp,
                                                           const GuardPolicy& policy,
                                                           double now_s,
                                                           const PreEatGuardOptions& pre_opts,
                                                           bool force_attempt) {
    AutoEatExecutionResult res{};
    if (!policy.allow_eat) {
        res.outcome = EatOutcome::PolicyDisabled;
        res.diagnostics.set(EatStopReason::Disabled, ErrorCode::None, "策略禁止自动吃食物");
        res.message = "策略禁止自动吃食物";
        return res;
    }
    if (policy.high_risk_no_touch || policy.defer_eat_while_casting) {
        res.outcome = EatOutcome::Deferred;
        res.message = "抛竿蓄力/高危期延迟进食";
        return res;
    }
    PreEatGuardResult pre = wait_pre_eat_ready(ctx, policy, pre_opts);
    if (pre.stopped) {
        res.outcome = EatOutcome::Stopped;
        res.error_code = ErrorCode::TaskCancelled;
        res.message = std::move(pre.message);
        return res;
    }
    if (pre.capture_failed) {
        res.outcome = EatOutcome::CaptureFailed;
        res.error_code = pre.error_code;
        res.message = std::move(pre.message);
        return res;
    }
    if (pre.overeat_dismissed) {
        res.outcome = EatOutcome::OvereatDismissed;
        res.overeat_cancelled = true;
        res.message = std::move(pre.message);
        const double end_t = ctx.clock.valid() ? std::max(now_s, ctx.clock.now_s()) : now_s;
        apply_post_eat_backoff(false, res, end_t);
        fp.invalidate();
        return res;
    }
    if (!pre.hud_ready) {
        if (pre.error_code == ErrorCode::GuardEatBlocked) {
            res.outcome = EatOutcome::CircuitBroken;
            res.error_code = ErrorCode::GuardEatBlocked;
            res.diagnostics.set(EatStopReason::StateBlocked, ErrorCode::GuardEatBlocked, pre.message);
            res.message = std::move(pre.message);
            return res;
        }
        res.outcome = EatOutcome::Deferred;
        res.hud_pre_blocked = true;
        res.diagnostics.set(EatStopReason::PreWaitTimeout, ErrorCode::None, pre.message);
        res.message = std::move(pre.message);
        return res;
    }
    if (++ctx.frame_seq == 0u) ctx.frame_seq = 1u;
    fp.reset_for_frame(pre.ready_frame.view(), ctx.frame_seq);
    const double cur_t = ctx.clock.valid() ? std::max(now_s, ctx.clock.now_s()) : now_s;
    return execute_eat(ctx, fp, policy, cur_t, force_attempt);
}

EatModalActionStatus AutoEatService::try_confirm_miracle_modal_checked(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    const GuardPolicy& policy,
    bool fast_small_roi_only) const {
    if (!ctx.ocr.valid() || ctx.mapper == nullptr || ctx.touch == nullptr || !fp.has_frame()) {
        return EatModalActionStatus::NotDetected;
    }
    const DetectedMiracleModal initial = detect_miracle_modal(ctx, fp, fast_small_roi_only);
    if (!initial.detected) {
        return EatModalActionStatus::NotDetected;
    }

    const Point default_confirm = ctx.mapper->map_point(PointSpec{Anchor::Center, 128.0, 96.0});
    const Point first_target = initial.confirm_pt.value_or(default_confirm);
    if (!ctx.capture_frame) {
        const bool sent = click_modal_target_with_retry(ctx, first_target);
        if (sent) {
            ctx.emit_log("检测到奇迹料理确认弹窗，已自动确认食用");
            if (ctx.clock.valid()) {
                (void)common::sleep_interruptible(&ctx.clock, 0.45, [&ctx]() { return ctx.should_stop(); });
            }
            return EatModalActionStatus::DismissedVerified;
        }
        ctx.emit_warn("奇迹料理确认弹窗点击失败");
        return EatModalActionStatus::StillOpenFailed;
    }

    const Point close_pt = ctx.mapper->point("close_button");
    const Point step2_pt = (initial.confirm_pt.has_value() && !points_near(*initial.confirm_pt, default_confirm, 12))
                               ? default_confirm
                               : close_pt;
    for (int step = 0; step < 3 && !ctx.should_stop(); ++step) {
        bool sent = false;
        if (step == 0) {
            sent = click_modal_target_with_retry(ctx, first_target);
            ctx.emit_log("检测到奇迹料理确认弹窗，第 1 步自动确认食用");
        } else if (step == 1) {
            sent = click_modal_target_with_retry(ctx, step2_pt);
            ctx.emit_warn("奇迹料理确认弹窗首击后仍在，第 2 步升级点击 (" +
                          std::to_string(step2_pt.x) + "," + std::to_string(step2_pt.y) + ")");
        } else {
            if (policy.allow_back_key) {
                ctx.touch->release_all();
                sent = ctx.touch->click_key(common::kAndroidKeyBack);
                ctx.emit_warn("奇迹料理确认弹窗前 2 步后仍在，第 3 步发送 BACK 键退出防卡死");
            } else if (!points_near(step2_pt, close_pt, 12)) {
                sent = click_modal_target_with_retry(ctx, close_pt);
                ctx.emit_warn("奇迹料理确认弹窗前 2 步后仍在，第 3 步尝试关闭钮防卡死");
            } else {
                break;
            }
        }
        (void)sent;
        if (ctx.clock.valid() &&
            !common::sleep_interruptible(&ctx.clock, 0.40, [&ctx]() { return ctx.should_stop(); })) {
            return EatModalActionStatus::StillOpenFailed;
        }
        perception::FramePerception verify_fp;
        auto cap = ctx.capture_into_perception(verify_fp);
        if (!cap.ok()) {
            ctx.emit_warn("奇迹料理确认弹窗复核抓帧失败");
            return EatModalActionStatus::StillOpenFailed;
        }
        if (!detect_miracle_modal(ctx, verify_fp).detected) {
            return EatModalActionStatus::DismissedVerified;
        }
    }
    ctx.emit_warn("奇迹料理确认弹窗经多步升级尝试仍未关闭，触发告警阻断继续点按");
    return EatModalActionStatus::StillOpenFailed;
}

bool AutoEatService::try_confirm_miracle_modal(ServiceContext& ctx, perception::FramePerception& fp) const {
    return try_confirm_miracle_modal_checked(ctx, fp, GuardPolicy::standard()) ==
           EatModalActionStatus::DismissedVerified;
}

EatModalActionStatus AutoEatService::dismiss_overeat_confirm_checked(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    const GuardPolicy& policy,
    bool fast_small_roi_only) const {
    if (!ctx.ocr.valid() || ctx.mapper == nullptr || ctx.touch == nullptr || !fp.has_frame()) {
        return EatModalActionStatus::NotDetected;
    }
    const DetectedOvereatModal initial = detect_overeat_modal(ctx, fp, fast_small_roi_only);
    if (!initial.detected) {
        return EatModalActionStatus::NotDetected;
    }

    const Point fallback_cancel = ctx.mapper->point("overeat_cancel");
    const Point close_pt = ctx.mapper->point("close_button");
    const Point first_target = initial.cancel_pt.value_or(fallback_cancel);

    if (!ctx.capture_frame) {
        const bool sent = click_modal_target_with_retry(ctx, first_target);
        if (!sent) {
            ctx.emit_warn("点击过饱确认弹窗取消按钮失败");
            return EatModalActionStatus::StillOpenFailed;
        }
        if (ctx.clock.valid()) {
            (void)common::sleep_interruptible(&ctx.clock, config_.overeat_cooldown_s,
                                              [&ctx]() { return ctx.should_stop(); });
        }
        return EatModalActionStatus::DismissedVerified;
    }

    // 闭环有界 3 步升级策略：OCR 取消框中心 -> overeat_cancel / close_button -> BACK 键兜底，
    // 每步必须重新抓帧复核过饱弹窗确已消失，严禁不校验直接返回成功。
    const bool has_distinct_ocr_cancel =
        initial.cancel_pt.has_value() && !points_near(*initial.cancel_pt, fallback_cancel, 12);
    const Point step2_target = has_distinct_ocr_cancel ? fallback_cancel : close_pt;
    const bool step2_used_close = !has_distinct_ocr_cancel;

    for (int step = 0; step < 3 && !ctx.should_stop(); ++step) {
        if (step == 0) {
            if (!click_modal_target_with_retry(ctx, first_target)) {
                ctx.emit_warn("第 1 步点击过饱确认弹窗取消按钮失败");
            }
        } else if (step == 1) {
            ctx.emit_warn("过饱确认弹窗首击未消失，第 2 步升级点击 (" +
                          std::to_string(step2_target.x) + "," + std::to_string(step2_target.y) + ")");
            (void)click_modal_target_with_retry(ctx, step2_target);
        } else {
            if (!step2_used_close && !policy.allow_back_key) {
                ctx.emit_warn("过饱确认弹窗前 2 步未消失，第 3 步升级点击右上关闭钮 (" +
                              std::to_string(close_pt.x) + "," + std::to_string(close_pt.y) + ")");
                (void)click_modal_target_with_retry(ctx, close_pt);
            } else if (policy.allow_back_key) {
                ctx.touch->release_all();
                ctx.emit_warn("过饱确认弹窗前 2 步仍未消失，第 3 步发送 BACK 键兜底关闭");
                (void)ctx.touch->click_key(common::kAndroidKeyBack);
            } else {
                break;
            }
        }

        if (ctx.clock.valid() &&
            !common::sleep_interruptible(&ctx.clock, 0.35, [&ctx]() { return ctx.should_stop(); })) {
            return EatModalActionStatus::StillOpenFailed;
        }
        perception::FramePerception verify_fp;
        auto cap = ctx.capture_into_perception(verify_fp);
        if (!cap.ok()) {
            ctx.emit_warn("过饱确认弹窗关闭后复核抓帧失败");
            return EatModalActionStatus::StillOpenFailed;
        }
        const DetectedOvereatModal after = detect_overeat_modal(ctx, verify_fp);
        if (!after.detected) {
            const double rem_cd = std::max(0.0, config_.overeat_cooldown_s - 0.35);
            if (rem_cd > 1e-6 && ctx.clock.valid()) {
                (void)common::sleep_interruptible(&ctx.clock, rem_cd, [&ctx]() { return ctx.should_stop(); });
            }
            return EatModalActionStatus::DismissedVerified;
        }
    }

    ctx.emit_warn("过饱确认弹窗经 3 步升级尝试仍未关闭，严禁误报成功并触发告警熔断");
    return EatModalActionStatus::StillOpenFailed;
}

bool AutoEatService::dismiss_overeat_confirm(ServiceContext& ctx, perception::FramePerception& fp) const {
    return dismiss_overeat_confirm_checked(ctx, fp, GuardPolicy::standard()) ==
           EatModalActionStatus::DismissedVerified;
}

} // namespace petit::services
