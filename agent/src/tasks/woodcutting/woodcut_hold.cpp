#include "woodcut_hold.hpp"

#include <algorithm>
#include <cmath>

#include "petit/common/runtime/timing.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/tool_service.hpp"
#include "../task_internal.hpp"

namespace petit::nav {

bool is_safe_interact_pill(const std::vector<OcrHit>& hits, std::string_view action_keyword) noexcept {
    if (hits.empty() || action_keyword.empty()) return false;
    // 排除雪球与常见友邻/NPC 对话交互胶囊（#1113：防砍树/采花时附近出现友邻误触对话）。
    if (petit::detail::find_ocr_any(
            hits, {"雪球", "对话", "交谈", "聊天", "打招呼", "送礼", "好友", "拜访", "查看"})) {
        return false;
    }
    return petit::detail::find_ocr_any(hits, {action_keyword}).has_value();
}

bool is_woodcut_interact_pill_allowed(const std::vector<OcrHit>& hits, bool shake) noexcept {
    return is_safe_interact_pill(hits, shake ? "摇树" : "拾取");
}

namespace {

// RAII 长按触点守卫：无论正常结束、提前松手、低体力补食还是外部打断，析构前必释放触点。
class ScopedHoldContact {
public:
    ScopedHoldContact(TouchGuard& touch, VirtualJoystick& joy, int contact) noexcept
        : touch_(touch), joy_(joy), contact_(contact) {}

    ScopedHoldContact(const ScopedHoldContact&) = delete;
    ScopedHoldContact& operator=(const ScopedHoldContact&) = delete;

    ~ScopedHoldContact() noexcept { release(TouchReleaseReason::Interact); }

    bool press(const Point& pt) noexcept {
        if (pressed_) return true;
        if (!touch_.down(contact_, pt.x, pt.y)) {
            return false;
        }
        pressed_ = true;
        return true;
    }

    bool release(TouchReleaseReason reason) noexcept {
        bool ok = true;
        if (pressed_) {
            ok = touch_.up(contact_);
            pressed_ = false;
        }
        joy_.release_all(reason);
        return ok && !touch_.is_pressed(contact_);
    }

    bool is_pressed() const noexcept { return pressed_ || touch_.is_pressed(contact_); }

private:
    TouchGuard& touch_;
    VirtualJoystick& joy_;
    int contact_ = VirtualJoystick::kActionContact;
    bool pressed_ = false;
};

bool sleep_interruptible(IClock& clock,
                         double seconds,
                         const std::function<bool()>& is_stopped) {
    return ::petit::common::sleep_interruptible(
        &clock,
        seconds,
        [&]() { return is_stopped && is_stopped(); },
        0.05);
}

} // namespace

bool is_valid_hold_chop_seconds(double seconds) noexcept {
    return std::isfinite(seconds) &&
           seconds >= kMinHoldChopSeconds - 1e-9 &&
           seconds <= kMaxHoldChopSeconds + 1e-9;
}

bool parse_chop_mode(std::string_view raw, std::string& out_normalized) noexcept {
    const std::string lower = common::to_lower_ascii(common::compact_ascii_ws(raw));
    if (lower.empty() || lower == "tap" || lower == "hits" || lower == "click") {
        out_normalized = "tap";
        return true;
    }
    if (lower == "hold" || lower == "long_press" || lower == "continuous") {
        out_normalized = "hold";
        return true;
    }
    return false;
}

HoldChopResult run_woodcut_hold_chop(TaskContext& ctx,
                                     VirtualJoystick& joy,
                                     Image& frame,
                                     const HoldChopOptions& opts,
                                     const HoldChopCallbacks& cb) {
    HoldChopResult out{};
    if (!ctx.touch || !ctx.mapper || !ctx.clock || !is_valid_hold_chop_seconds(opts.duration_s)) {
        out.status = HoldChopStatus::InvalidConfig;
        out.reason = "长按挥斧参数无效（需在 1.0~15.0 秒范围内）";
        return out;
    }

    auto stopped = [&]() -> bool {
        if (ctx.should_stop()) return true;
        if (cb.is_stopped && cb.is_stopped()) return true;
        return false;
    };

    const double poll_s = std::clamp(
        std::isfinite(opts.poll_interval_s) ? opts.poll_interval_s : kDefaultHoldChopPollIntervalS,
        0.05,
        1.0);
    const int contact =
        joy.is_multitouch() ? VirtualJoystick::kActionContact : VirtualJoystick::kMoveContact;
    const Point cast_pt = ctx.mapper->point("cast_button");

    const double start_s = ctx.clock->now_s();
    double remaining_s = opts.duration_s;
    bool ate_once = false;
    bool recheck_axe_after_eat = false;
    constexpr double kPostEatAxeRecheckWaitS = 0.25;

    while (remaining_s > 1e-6) {
        if (stopped()) {
            joy.release_all(TouchReleaseReason::UserStop);
            out.status = HoldChopStatus::Stopped;
            out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
            out.released_cleanly = !ctx.touch->is_pressed(contact);
            out.reason = "到达时限或任务已停止";
            return out;
        }

        // 起按前先复核体力，避免带低体力直接长按。
        if (!frame.empty() && cb.is_low_stamina && cb.is_low_stamina(frame.view())) {
            joy.release_all(TouchReleaseReason::Interact);
            if (!opts.auto_eat || ate_once || !cb.try_auto_eat) {
                out.status = HoldChopStatus::LowStamina;
                out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                out.released_cleanly = !ctx.touch->is_pressed(contact);
                out.reason = "体力不足，已停手";
                return out;
            }
            ate_once = true;
            if (!cb.try_auto_eat(frame)) {
                out.status = HoldChopStatus::LowStamina;
                out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                out.released_cleanly = !ctx.touch->is_pressed(contact);
                out.reason = "补食未确认，已停手";
                return out;
            }
            recheck_axe_after_eat = true;
        }

        if (!frame.empty() && cb.is_axe_ready && !cb.is_axe_ready(frame.view())) {
            bool axe_ok = false;
            if (recheck_axe_after_eat) {
                // 进食结束瞬间右下工具图标可能短暂淡出，等待 0.25s（可中断）后重抓一帧复核。
                if (!sleep_interruptible(*ctx.clock, kPostEatAxeRecheckWaitS, stopped)) {
                    joy.release_all(TouchReleaseReason::UserStop);
                    out.status = HoldChopStatus::Stopped;
                    out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                    out.released_cleanly = !ctx.touch->is_pressed(contact);
                    out.reason = "到达时限或任务已停止";
                    return out;
                }
                if (cb.capture_frame) {
                    if (Image recheck = cb.capture_frame(); !recheck.empty()) {
                        frame = std::move(recheck);
                    }
                }
                axe_ok = !frame.empty() && cb.is_axe_ready(frame.view());
            }
            if (!axe_ok) {
                out.status = HoldChopStatus::AxeNotReady;
                out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                out.released_cleanly = !ctx.touch->is_pressed(contact);
                out.reason = "未能复核斧头就绪";
                return out;
            }
        }
        recheck_axe_after_eat = false;

        const bool had_pickup_before =
            (!frame.empty() && cb.has_pickup_pill) ? cb.has_pickup_pill(frame.view()) : false;
        const Image baseline_frame = frame.clone();

        ScopedHoldContact guard(*ctx.touch, joy, contact);
        if (!guard.press(cast_pt)) {
            out.status = HoldChopStatus::TouchFailed;
            out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
            out.released_cleanly = !ctx.touch->is_pressed(contact);
            out.reason = "长按挥斧触控未受理";
            return out;
        }

        const double seg_start_s = ctx.clock->now_s();
        const double seg_target_s = remaining_s;
        bool need_resume_after_eat = false;

        while (true) {
            const double seg_elapsed = std::max(0.0, ctx.clock->now_s() - seg_start_s);
            const double seg_left = seg_target_s - seg_elapsed;
            if (seg_left <= 1e-6) {
                break;
            }
            const double wait_s = std::min(poll_s, seg_left);
            if (!sleep_interruptible(*ctx.clock, wait_s, stopped)) {
                out.released_cleanly = guard.release(TouchReleaseReason::UserStop);
                out.status = HoldChopStatus::Stopped;
                out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                out.reason = "到达时限或任务已停止";
                return out;
            }

            const Image prev_frame = frame.clone();
            if (cb.capture_frame) {
                Image latest = cb.capture_frame();
                if (latest.empty()) {
                    out.released_cleanly = guard.release(TouchReleaseReason::Risk);
                    out.status = HoldChopStatus::FrameFailed;
                    out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                    out.reason = "长按挥斧期间截帧失败";
                    return out;
                }
                frame = std::move(latest);
            }
            ++out.poll_count;
            if (!cb.has_hit_feedback) {
                out.hit_confirmed = true;
            } else if (!out.hit_confirmed && !frame.empty()) {
                if ((!prev_frame.empty() && cb.has_hit_feedback(prev_frame.view(), frame.view())) ||
                    (!baseline_frame.empty() &&
                     cb.has_hit_feedback(baseline_frame.view(), frame.view()))) {
                    out.hit_confirmed = true;
                }
            }

            if (!frame.empty() && cb.is_bag_full && cb.is_bag_full(frame.view())) {
                out.released_cleanly = guard.release(TouchReleaseReason::Interact);
                out.status = HoldChopStatus::BagFull;
                out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                out.reason = "背包已满";
                return out;
            }

            if (!frame.empty() && cb.is_low_stamina && cb.is_low_stamina(frame.view())) {
                out.released_cleanly = guard.release(TouchReleaseReason::Interact);
                const double consumed = std::max(0.0, ctx.clock->now_s() - seg_start_s);
                remaining_s = std::max(0.0, seg_target_s - consumed);
                if (!opts.auto_eat || ate_once || !cb.try_auto_eat) {
                    out.status = HoldChopStatus::LowStamina;
                    out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                    out.reason = "体力不足，已停手";
                    return out;
                }
                ate_once = true;
                if (!cb.try_auto_eat(frame)) {
                    out.status = HoldChopStatus::LowStamina;
                    out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                    out.reason = "补食未确认，已停手";
                    return out;
                }
                recheck_axe_after_eat = true;
                need_resume_after_eat = (remaining_s > 0.05);
                break;
            }

            if (!frame.empty() && cb.has_trunk && !cb.has_trunk(frame.view())) {
                out.released_cleanly = guard.release(TouchReleaseReason::Interact);
                out.status = HoldChopStatus::EarlyReleasedTreeFelled;
                out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                out.hit_confirmed = true;
                out.reason = "检测到树干已倒，提前松手";
                return out;
            }

            if (!frame.empty() && cb.has_pickup_pill && !had_pickup_before &&
                cb.has_pickup_pill(frame.view())) {
                out.released_cleanly = guard.release(TouchReleaseReason::Interact);
                out.status = HoldChopStatus::EarlyReleasedPickupDrop;
                out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
                out.hit_confirmed = true;
                out.reason = "检测到掉落物出现，提前松手";
                return out;
            }
        }

        if (need_resume_after_eat) {
            continue;
        }

        out.released_cleanly = guard.release(TouchReleaseReason::Interact);
        out.status = HoldChopStatus::CompletedDuration;
        out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
        out.reason = "长按挥斧达到设定时长";
        return out;
    }

    out.status = HoldChopStatus::CompletedDuration;
    out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
    out.released_cleanly = !ctx.touch->is_pressed(contact);
    out.reason = "长按挥斧完成";
    return out;
}

bool ensure_woodcut_axe_equipped(TaskContext& ctx,
                                 VirtualJoystick& joy,
                                 Image& frame,
                                 const std::function<bool()>& is_stopped,
                                 const std::function<void(double)>& wait_fn,
                                 const std::function<Image()>& capture_fn) {
    auto stopped = [&]() { return is_stopped ? is_stopped() : ctx.should_stop(); };
    if (frame.empty() || stopped() || ctx.mapper == nullptr) return false;

    services::ServiceContext sctx = petit::detail::make_service_context(ctx);
    sctx.is_stopping = stopped;
    if (wait_fn) {
        sctx.clock.sleep_fn = wait_fn;
    }
    if (capture_fn) {
        sctx.capture_frame = [&capture_fn]() -> Result<Image> {
            Image f = capture_fn();
            if (f.empty()) {
                return Result<Image>::failure(ErrorCode::PerceptionEmptyFrame, "白线砍树抓帧失败");
            }
            return Result<Image>::success(std::move(f));
        };
    }

    perception::FramePerception fp;
    fp.reset_for_frame(frame.view(), 1);
    services::ToolService tool_svc;
    if (tool_svc.probe_axe_ready(sctx, fp)) return true;

    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr) {
        return false;
    }
    // 非实机单元测试（无 resolver/coastal_ai）不自动点工具轮，保持原报错路径以免破坏既有单测。
    const bool live_runtime = (ctx.resolver != nullptr || ctx.coastal_ai != nullptr);
    if (!live_runtime) {
        return false;
    }

    // 砍树开局一次性切斧授权（allow_tool_wheel=true）；运行期进食/巡航继续严守 GuardPolicy::woodcutting()。
    services::GuardPolicy policy = services::GuardPolicy::woodcutting_startup();
    policy.release_joystick = [&joy]() { joy.release_all(TouchReleaseReason::Interact); };
    Image updated_frame;
    const auto res = tool_svc.set_tool_equipped(
        sctx, fp, services::ToolKind::Axe, /*want_equipped=*/true, policy, {}, &updated_frame);
    if (!updated_frame.empty()) {
        frame = std::move(updated_frame);
    }
    return res.ok();
}

bool has_woodcut_pickup_pill(TaskContext& ctx,
                             const ImageView& frame,
                             const std::function<bool()>& is_stopped) {
    auto stopped = [&]() { return is_stopped ? is_stopped() : ctx.should_stop(); };
    if (!ctx.ocr || !ctx.mapper || stopped()) return false;
    for (const Rect& box : PickupDetector::detect_dark_interact_pills(frame, *ctx.mapper)) {
        if (stopped()) return false;
        const auto hits = petit::detail::ocr_roi(ctx, frame, box);
        if (is_woodcut_interact_pill_allowed(hits, /*shake=*/false)) {
            return true;
        }
    }
    return false;
}

bool interact_woodcut_pill(TaskContext& ctx,
                           VirtualJoystick& joy,
                           Image& frame,
                           bool shake,
                           const std::function<bool()>& is_stopped,
                           const std::function<bool(Image&, double, bool)>& capture_settled_fn,
                           bool quiet_if_missing,
                           int* out_actions) {
    if (out_actions != nullptr) *out_actions = 0;
    auto stopped = [&]() { return is_stopped ? is_stopped() : ctx.should_stop(); };
    if (!ctx.ocr) return !stopped();
    int empty_retries = 0;
    int holds = 0;
    // 拾取采用 0.85s 长按范围吸取（最多 2 拍，1 拍即可吸尽周围木头与果实）；摇树保持单次短点按。
    const int max_actions = shake ? 1 : 2;
    const int max_empty_retries = shake ? 0 : (quiet_if_missing ? 1 : kWoodcutPickupMaxRetries);
    for (int i = 0; i < max_actions && !stopped(); ++i) {
        bool acted = false;
        for (const Rect& box :
             PickupDetector::detect_dark_interact_pills(frame.view(), *ctx.mapper)) {
            if (stopped()) return false;
            const auto hits = petit::detail::ocr_roi(ctx, frame.view(), box);
            if (!is_woodcut_interact_pill_allowed(hits, shake)) {
                continue;
            }
            bool press_ok = false;
            if (shake) {
                press_ok = joy.tap_action(box.center(), 0.05, false);
            } else {
                joy.release_all(TouchReleaseReason::Interact);
                press_ok = petit::common::hold_click_action(
                    ctx.touch,
                    ctx.clock,
                    box.center().x,
                    box.center().y,
                    kWoodcutPickupHoldSeconds,
                    stopped);
            }
            // 小胶囊消失可能不触发全屏大面积差异，长按/点击后按定时结算重新抓帧继续校验，防止假报错中断。
            if (stopped() || !press_ok ||
                !capture_settled_fn(frame, 0.28, /*require_change=*/false)) {
                return false;
            }
            ++holds;
            if (!shake) {
                PETIT_DBG_LOG(ctx, "[WOODCUT] pickup_hold count=" + std::to_string(holds) +
                                       " pt=(" + std::to_string(box.center().x) + "," +
                                       std::to_string(box.center().y) + ")");
            }
            acted = true;
            break;
        }
        if (!acted) {
            // #1113：砍树收刀后掉落木头/果实落地并弹出「拾取」胶囊约需 0.4~0.6s，
            // 短轮询等待（最多 5 x 0.12s = 0.60s，见胶囊即刻长按吸取）；若仍未确认拾取提示则安全跳过。
            if (!shake && holds == 0 && empty_retries < max_empty_retries) {
                ++empty_retries;
                if (!capture_settled_fn(frame, kWoodcutPickupRetryWaitS, /*require_change=*/false)) {
                    return false;
                }
                --i;
                continue;
            }
            if (!shake && holds == 0 && !quiet_if_missing) {
                petit::detail::emit_info(ctx, "砍树后未确认拾取提示（可能附近存在友邻或无掉落），跳过交互继续巡逻");
            }
            break;
        }
    }
    if (out_actions != nullptr) *out_actions = holds;
    return !stopped();
}

} // namespace petit::nav
