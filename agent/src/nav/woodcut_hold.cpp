#include "woodcut_hold.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

#include "../task_internal.hpp"

namespace petit::nav {

bool is_woodcut_interact_pill_allowed(const std::vector<OcrHit>& hits, bool shake) noexcept {
    if (hits.empty()) return false;
    // 排除雪球与常见友邻/NPC 对话交互胶囊（#1113：防砍树后附近出现友邻时误触对话）。
    if (detail::find_ocr_any(
            hits, {"雪球", "对话", "交谈", "聊天", "打招呼", "送礼", "好友", "拜访", "查看"})) {
        return false;
    }
    return detail::find_ocr_any(hits, {shake ? "摇树" : "拾取"}).has_value();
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
    constexpr double kSliceS = 0.05;
    double remaining = std::max(0.0, seconds);
    while (remaining > 1e-6) {
        if (is_stopped && is_stopped()) {
            return false;
        }
        const double step = std::min(remaining, kSliceS);
        clock.sleep_s(step);
        remaining -= step;
    }
    return !(is_stopped && is_stopped());
}

} // namespace

bool is_valid_hold_chop_seconds(double seconds) noexcept {
    return std::isfinite(seconds) &&
           seconds >= kMinHoldChopSeconds - 1e-9 &&
           seconds <= kMaxHoldChopSeconds + 1e-9;
}

bool parse_chop_mode(std::string_view raw, std::string& out_normalized) noexcept {
    std::string lower;
    lower.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (!std::isspace(ch)) {
            lower.push_back(static_cast<char>(std::tolower(ch)));
        }
    }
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
        }

        if (!frame.empty() && cb.is_axe_ready && !cb.is_axe_ready(frame.view())) {
            out.status = HoldChopStatus::AxeNotReady;
            out.elapsed_s = std::max(0.0, ctx.clock->now_s() - start_s);
            out.released_cleanly = !ctx.touch->is_pressed(contact);
            out.reason = "未能复核斧头就绪";
            return out;
        }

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

} // namespace petit::nav
