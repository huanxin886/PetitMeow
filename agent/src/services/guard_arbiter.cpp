#include "petit/services/guard_arbiter.hpp"

#include <string>
#include <utility>

namespace petit::services {

GuardArbiter::GuardArbiter(SessionNetworkQuota* shared_quota)
    : overlay_guard_(shared_quota) {}

InterruptKind GuardArbiter::classify_overlay_interrupt(const OverlayVerdict& ov) noexcept {
    switch (ov.kind) {
    case OverlayKind::None:
        return InterruptKind::None;
    case OverlayKind::NetworkFatalRisk:
        return InterruptKind::NetworkFatal;
    case OverlayKind::PaymentRiskBlocked:
        return InterruptKind::PaymentRiskBlocked;
    case OverlayKind::NetworkDisconnect:
        return ov.network_quota_exhausted ? InterruptKind::NetworkFatal : InterruptKind::NetworkDisconnect;
    case OverlayKind::BattlePassFreeClaim:
    case OverlayKind::MonthlyCardReward:
    case OverlayKind::RewardPopup:
    case OverlayKind::GuideModal:
    case OverlayKind::BlankCloseOverlay:
        return InterruptKind::BlockingOverlay;
    case OverlayKind::FriendSummary:
    case OverlayKind::IncomingCall:
        return InterruptKind::SocialOverlay;
    }
    return InterruptKind::None;
}

bool GuardArbiter::evaluate_eat_need(
    perception::FramePerception& fp,
    const ServiceContext& ctx,
    const GuardPolicy& policy,
    double now_s,
    const GuardEvalOptions& opts) {
    if (!opts.check_eat || !fp.has_frame()) {
        return false;
    }
    if (opts.evaluate_eat) {
        return opts.evaluate_eat(fp, ctx, policy, now_s);
    }
    const auto& food_slot = fp.get_or_compute_food([&](const ImageView& frame) -> perception::FoodPerception {
        perception::FoodPerception out{};
        if (ctx.food == nullptr || ctx.mapper == nullptr || frame.empty()) {
            return out;
        }
        const FoodStatus st = ctx.food->inspect(frame, *ctx.mapper);
        out.hud_visible = st.hud_visible;
        out.hunger_zero = st.hunger_zero;
        out.low_stamina_toast = st.low_stamina_toast;
        out.food_configured = st.food_configured;
        out.food_slot_visible = st.food_slot_visible;
        out.food_bag_open = st.food_bag_open;
        out.zero_score = st.zero_score;
        out.toast_score = st.toast_score;
        return out;
    });
    return food_slot.hunger_zero || food_slot.low_stamina_toast;
}

GuardVerdict GuardArbiter::evaluate(
    perception::FramePerception& fp,
    const ServiceContext& ctx,
    const GuardPolicy& policy,
    double now_s,
    const GuardEvalOptions& opts) {
    GuardVerdict verdict{};
    if (!fp.has_frame() || ctx.mapper == nullptr) {
        return verdict;
    }

    // ---- 阶段 1：高优弹窗与中断（断网 / 付费风控 / 月卡 / 通行证 / 领奖 / 教学 / 来电 / 好友总结） ----
    const OverlayVerdict ov = overlay_guard_.evaluate_overlay(fp, ctx, policy, now_s, opts.overlay);
    if (ov.detected()) {
        verdict.overlay = ov;
        verdict.kind = classify_overlay_interrupt(ov);
        verdict.error_code = ov.error_code;
        verdict.requires_stop = ov.requires_stop;
        verdict.summary = ov.detail.empty() ? std::string(overlay_kind_to_string(ov.kind)) : ov.detail;

        if (verdict.kind == InterruptKind::NetworkFatal ||
            verdict.kind == InterruptKind::PaymentRiskBlocked) {
            verdict.permitted_by_policy = false;
            return verdict;
        }
        if (verdict.kind == InterruptKind::NetworkDisconnect) {
            verdict.permitted_by_policy = policy.can_act_network_reconnect();
            verdict.deferred_by_policy = !verdict.permitted_by_policy;
            return verdict;
        }
        if (ov.kind == OverlayKind::IncomingCall) {
            verdict.permitted_by_policy = policy.can_act_incoming_call();
            verdict.deferred_by_policy = !verdict.permitted_by_policy;
            return verdict;
        }
        verdict.permitted_by_policy = policy.can_act_overlay();
        verdict.deferred_by_policy = !verdict.permitted_by_policy;
        return verdict;
    }

    // ---- 阶段 2：对话（次高优先级，阻塞常规进食） ----
    if (opts.check_dialogue) {
        const DialogueVerdict dv = dialogue_service_.evaluate(fp, ctx, policy, now_s);
        if (dv.has_dialogue()) {
            verdict.dialogue = dv;
            if (dv.is_blocked_forbid()) {
                verdict.kind = InterruptKind::PaymentRiskBlocked;
                verdict.error_code = ErrorCode::GuardPaymentRiskBlocked;
                verdict.permitted_by_policy = false;
                verdict.summary = dv.detail;
                return verdict;
            }
            verdict.kind = InterruptKind::Dialogue;
            verdict.error_code = dv.error_code;
            verdict.permitted_by_policy = dv.should_advance() && policy.can_act_dialogue();
            verdict.deferred_by_policy = dv.should_advance() && !policy.can_act_dialogue();
            verdict.summary = dv.detail.empty() ? std::string(dialogue_status_to_string(dv.status)) : dv.detail;
            return verdict;
        }
    }

    // ---- 阶段 3：进食（最低优先级，受 allow_eat / defer_eat_while_casting / high_risk_no_touch 管控） ----
    if (evaluate_eat_need(fp, ctx, policy, now_s, opts)) {
        verdict.kind = InterruptKind::EatNeeded;
        verdict.eat_needed = true;
        verdict.permitted_by_policy = policy.can_act_eat();
        verdict.deferred_by_policy = !verdict.permitted_by_policy;
        verdict.summary = verdict.deferred_by_policy ? "eat_deferred_by_policy" : "eat_needed";
        return verdict;
    }

    return verdict;
}

GuardActionResult GuardArbiter::run_guards(
    ServiceContext& ctx,
    perception::FramePerception& fp,
    const GuardPolicy& policy,
    const GuardRunOptions& opts) {
    GuardActionResult out{};
    if (ctx.should_stop()) {
        out.outcome = GuardActionOutcome::Blocked;
        out.error_code = ErrorCode::TaskCancelled;
        out.message = "guard_arbiter: stopped";
        return out;
    }

    const double now_s = ctx.clock.now_s();
    out.verdict = evaluate(fp, ctx, policy, now_s, opts.eval);
    out.kind = out.verdict.kind;
    out.error_code = out.verdict.error_code;
    out.requires_stop = out.verdict.requires_stop;

    if (!out.verdict.has_interrupt()) {
        out.outcome = GuardActionOutcome::None;
        return out;
    }

    // 1. 强风控 / 断网熔断 / 付费风险：严禁点击！
    if (out.kind == InterruptKind::NetworkFatal || out.kind == InterruptKind::PaymentRiskBlocked) {
        if (out.verdict.overlay.detected()) {
            out.overlay_result = overlay_guard_.handle_overlay(ctx, fp, out.verdict.overlay, policy);
            out.error_code = out.overlay_result.error_code;
            out.requires_stop = out.overlay_result.requires_stop;
            out.message = out.overlay_result.message;
        } else {
            out.error_code = (out.error_code != ErrorCode::None)
                                 ? out.error_code
                                 : ErrorCode::GuardPaymentRiskBlocked;
            out.message = out.verdict.summary;
        }
        out.outcome = GuardActionOutcome::Blocked;
        return out;
    }

    // 2. 策略禁止触控 / 蓄力延迟：0 点击安全退让！
    if (out.verdict.deferred_by_policy || policy.high_risk_no_touch) {
        out.outcome = GuardActionOutcome::DeferredByPolicy;
        out.message = "guard_arbiter: deferred by GuardPolicy (" + out.verdict.summary + ")";
        return out;
    }

    // 3. 弹窗 / 断网 / 社交浮窗处置。
    if (out.kind == InterruptKind::NetworkDisconnect ||
        out.kind == InterruptKind::BlockingOverlay ||
        out.kind == InterruptKind::SocialOverlay) {
        out.overlay_result = overlay_guard_.handle_overlay(ctx, fp, out.verdict.overlay, policy);
        out.error_code = out.overlay_result.error_code;
        out.requires_stop = out.overlay_result.requires_stop;
        out.message = out.overlay_result.message;
        if (out.overlay_result.deferred_by_policy) {
            out.outcome = GuardActionOutcome::DeferredByPolicy;
        } else if (out.overlay_result.blocked_unsafe || out.overlay_result.circuit_open) {
            out.outcome = GuardActionOutcome::Blocked;
            if (out.overlay_result.circuit_open && policy.release_joystick_before_act) {
                out.joystick_released = true;
            }
        } else if (out.overlay_result.handled) {
            out.outcome = GuardActionOutcome::Handled;
            out.joystick_released = policy.release_joystick_before_act;
        } else {
            out.outcome = GuardActionOutcome::Failed;
        }
        return out;
    }

    // 4. 对话处置。
    if (out.kind == InterruptKind::Dialogue) {
        if (!out.verdict.dialogue.should_advance()) {
            out.outcome = GuardActionOutcome::Blocked;
            out.message = out.verdict.summary;
            return out;
        }
        out.dialogue_result = dialogue_service_.advance(ctx, fp, policy);
        out.error_code = out.dialogue_result.error_code;
        out.message = out.dialogue_result.message;
        if (out.dialogue_result.deferred_by_policy) {
            out.outcome = GuardActionOutcome::DeferredByPolicy;
        } else if (out.dialogue_result.acted) {
            out.outcome = GuardActionOutcome::Handled;
            out.joystick_released = policy.release_joystick_before_act;
        } else {
            out.outcome = GuardActionOutcome::Failed;
        }
        return out;
    }

    // 5. 进食处置（由外层或 AutoEatService 通过 execute_eat 钩子注入）。
    if (out.kind == InterruptKind::EatNeeded) {
        if (!policy.can_act_eat()) {
            out.outcome = GuardActionOutcome::DeferredByPolicy;
            out.message = "guard_arbiter: eat deferred by GuardPolicy";
            return out;
        }
        if (!opts.execute_eat) {
            out.outcome = GuardActionOutcome::DeferredByPolicy;
            out.message = "guard_arbiter: eat handler not bound";
            return out;
        }
        if (policy.release_joystick_before_act) {
            policy.prepare_touch_safely(ctx.touch);
            out.joystick_released = true;
        }
        const auto eat_res = opts.execute_eat(ctx, fp, policy, now_s);
        out.error_code = eat_res.code;
        if (eat_res.ok() && eat_res.value) {
            out.outcome = GuardActionOutcome::Handled;
            out.message = "eat_executed";
        } else if (!eat_res.ok()) {
            out.outcome = (eat_res.code == ErrorCode::GuardEatBlocked)
                              ? GuardActionOutcome::Blocked
                              : GuardActionOutcome::Failed;
            out.message = eat_res.error;
        } else {
            out.outcome = GuardActionOutcome::None;
            out.message = "eat_not_needed";
        }
        return out;
    }

    return out;
}

void GuardArbiter::reset() noexcept {
    overlay_guard_.reset_frame_cache();
    dialogue_service_.reset();
}

} // namespace petit::services
