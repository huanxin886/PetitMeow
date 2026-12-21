#include "woodcut_hold.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

#include "petit/axe_probe.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/exploration_vision.hpp"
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

bool ensure_woodcut_axe_equipped(TaskContext& ctx,
                                 VirtualJoystick& joy,
                                 Image& frame,
                                 const std::function<bool()>& is_stopped,
                                 const std::function<void(double)>& wait_fn,
                                 const std::function<Image()>& capture_fn) {
    auto stopped = [&]() { return is_stopped ? is_stopped() : ctx.should_stop(); };
    if (frame.empty() || stopped()) return false;
    if (route_axe_ready(ctx, frame.view())) return true;
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        return false;
    }
    // 非实机单元测试（无 resolver/coastal_ai）不自动点工具轮，保持原报错路径以免破坏既有单测。
    const bool live_runtime = (ctx.resolver != nullptr || ctx.coastal_ai != nullptr);
    if (!live_runtime) {
        return false;
    }

    auto wait = [&](double s) {
        if (wait_fn) {
            wait_fn(s);
        } else {
            ctx.clock->sleep_s(s);
        }
    };
    auto capture = [&]() -> Image {
        if (capture_fn) return capture_fn();
        if (stopped()) return {};
        auto f = ctx.frames->capture();
        return (f.ok() && !stopped()) ? std::move(f.value) : Image{};
    };

    // #1063/#1052：移动停步瞬间可能出现斧头图标瞬时模糊/遮挡；先放开摇杆并复查 2 次确认真未持斧，
    // 避免误展开工具轮切换斧头或原地挥空偏移。
    joy.release_all(TouchReleaseReason::Interact);
    for (int recheck = 0; recheck < kWoodcutAxeConfirmRechecks && !stopped(); ++recheck) {
        wait(kWoodcutAxeConfirmDelayS);
        if (stopped()) return false;
        Image settled = capture();
        if (!settled.empty()) {
            frame = std::move(settled);
            if (route_axe_ready(ctx, frame.view())) {
                return true;
            }
        }
    }

    // 复用移动端长按右侧工具切换圆钮 (1165,360) 展开微弧工具栏，再通过 OCR 或兜底坐标切换「镐斧」。
    constexpr double kExpandDiffThreshold = 18.0;
    constexpr int kMaxAttempts = 2;
    const Point wheel = ctx.mapper->point("tool_wheel");
    const Rect panel_roi = ctx.mapper->map_roi({Anchor::TopRight, -320.0, 40.0, 150.0, 220.0});
    const Rect bar_roi = ctx.mapper->map_roi({Anchor::TopRight, -400.0, 10.0, 310.0, 630.0});
    const Point fallback_axe = ctx.mapper->map_point({Anchor::TopRight, -260.0, 288.0});

    Image before_gray = to_gray8(frame.view().subview(panel_roi));
    detail::emit_info(ctx, "白线砍树：当前未手持斧头，正在长按右侧工具钮展开工具栏自动切换「镐斧」……");

    for (int attempt = 1; attempt <= kMaxAttempts && !stopped(); ++attempt) {
        if (attempt > 1) {
            Image bc = capture();
            if (!bc.empty()) {
                if (route_axe_ready(ctx, bc.view())) {
                    frame = std::move(bc);
                    return true;
                }
                before_gray = to_gray8(bc.view().subview(panel_roi));
            }
        }
        (void)detail::hold_click_action(ctx, wheel, 0.65);
        wait(0.45);
        if (stopped()) return false;

        Image wc = capture();
        if (wc.empty()) continue;
        if (route_axe_ready(ctx, wc.view())) {
            frame = std::move(wc);
            return true;
        }

        Point axe_pt = fallback_axe;
        bool ocr_found = false;
        if (ctx.ocr != nullptr) {
            if (auto hit = detail::find_ocr_roi(ctx, wc.view(), bar_roi, {"镐斧", "鎬斧", "斧头", "斧頭"});
                hit.has_value()) {
                axe_pt = hit->box.center();
                ocr_found = true;
            } else if (auto hit2 = detail::find_ocr_roi(ctx, wc.view(), bar_roi, {"斧"});
                       hit2.has_value()) {
                axe_pt = hit2->box.center();
                ocr_found = true;
            }
        }

        const Image after_gray = to_gray8(wc.view().subview(panel_roi));
        double diff = 0.0;
        if (!before_gray.empty() && before_gray.width() == after_gray.width() &&
            before_gray.height() == after_gray.height()) {
            diff = mean_absdiff_gray(before_gray.view(), after_gray.view());
        }

        if (ocr_found || diff >= kExpandDiffThreshold) {
            detail::emit_info(ctx, ocr_found
                                       ? "白线砍树：OCR 已识别工具栏「镐斧」，点击切换"
                                       : ("白线砍树：已确认工具栏展开（帧差=" +
                                          std::to_string(static_cast<int>(std::lround(diff))) +
                                          "），点击回退坐标切换「镐斧」"));
            (void)ctx.touch->click(axe_pt.x, axe_pt.y);
            wait(0.80);
            for (int check = 0; check < 2 && !stopped(); ++check) {
                Image after = capture();
                if (!after.empty() && route_axe_ready(ctx, after.view())) {
                    frame = std::move(after);
                    detail::emit_info(ctx, "白线砍树：已自动切换为「镐斧」");
                    return true;
                }
                wait(0.40);
            }
        } else {
            detail::emit_warn(ctx, "白线砍树：第 " + std::to_string(attempt) + "/" +
                                       std::to_string(kMaxAttempts) +
                                       " 次未确认工具栏展开（帧差=" +
                                       std::to_string(static_cast<int>(std::lround(diff))) +
                                       "），准备重试");
        }
        before_gray = after_gray;
    }
    return false;
}

bool has_woodcut_pickup_pill(TaskContext& ctx,
                             const ImageView& frame,
                             const std::function<bool()>& is_stopped) {
    auto stopped = [&]() { return is_stopped ? is_stopped() : ctx.should_stop(); };
    if (!ctx.ocr || !ctx.mapper || stopped()) return false;
    for (const Rect& box : PickupDetector::detect_dark_interact_pills(frame, *ctx.mapper)) {
        if (stopped()) return false;
        const auto hits = detail::ocr_roi(ctx, frame, box);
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
                           const std::function<bool(Image&, double, bool)>& capture_settled_fn) {
    auto stopped = [&]() { return is_stopped ? is_stopped() : ctx.should_stop(); };
    if (!ctx.ocr) return !stopped();
    bool retried_first_pickup = false;
    int holds = 0;
    const int max_taps = shake ? 1 : 4;
    for (int i = 0; i < max_taps && !stopped(); ++i) {
        bool clicked = false;
        for (const Rect& box :
             PickupDetector::detect_dark_interact_pills(frame.view(), *ctx.mapper)) {
            if (stopped()) return false;
            const auto hits = detail::ocr_roi(ctx, frame.view(), box);
            if (!is_woodcut_interact_pill_allowed(hits, shake)) {
                continue;
            }
            // 小胶囊消失可能不触发全屏大面积差异，点击后按定时结算重新抓帧继续校验，防止假报错中断。
            if (stopped() || !joy.tap_action(box.center(), 0.05, false) ||
                !capture_settled_fn(frame, 0.30, /*require_change=*/false)) {
                return false;
            }
            ++holds;
            clicked = true;
            break;
        }
        if (!clicked) {
            // #1113：砍树收刀后掉落物可能延迟出现，首次未见「拾取」胶囊时等待 0.12s 复抓一次再判；
            // 若仍未确认「拾取」提示（如附近存在友邻导致交互为对话或无掉落），不按交互直接跳过。
            if (!shake && holds == 0 && !retried_first_pickup) {
                retried_first_pickup = true;
                if (!capture_settled_fn(frame, kWoodcutPickupRetryWaitS, /*require_change=*/false)) {
                    return false;
                }
                --i;
                continue;
            }
            if (!shake && holds == 0) {
                detail::emit_info(ctx, "砍树后未确认拾取提示（可能附近存在友邻或无掉落），跳过交互继续巡逻");
            }
            break;
        }
    }
    return !stopped();
}

} // namespace petit::nav
