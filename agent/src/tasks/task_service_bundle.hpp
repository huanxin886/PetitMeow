#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "petit/common/runtime/timing.hpp"
#include "petit/image.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/dialogue_service.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/services/tool_service.hpp"
#include "task_internal.hpp"

namespace petit::detail {

// L3 轻量纯组合服务包（零虚继承）：
// 封装 TaskContext / ServiceContext / FramePerception / 单调帧序号 / 截止时间 / 按需懒持有 L2 服务，
// 并通过 RAII 守卫强制双向同步 ctx.food->bag_backoff()，彻底消除手写拷贝与漏回写隐患。
class TaskServiceBundle {
public:
    explicit TaskServiceBundle(TaskContext& ctx, double deadline_s = 1e18)
        : ctx_(ctx), sctx_(make_service_context(ctx)), deadline_(deadline_s) {
        sctx_.is_stopping = [this]() { return stopped(); };
    }

    TaskServiceBundle(const TaskServiceBundle&) = delete;
    TaskServiceBundle& operator=(const TaskServiceBundle&) = delete;

    [[nodiscard]] TaskContext& ctx() noexcept { return ctx_; }
    [[nodiscard]] const TaskContext& ctx() const noexcept { return ctx_; }
    [[nodiscard]] services::ServiceContext& sctx() noexcept { return sctx_; }
    [[nodiscard]] const services::ServiceContext& sctx() const noexcept { return sctx_; }
    [[nodiscard]] perception::FramePerception& fp() noexcept { return fp_; }
    [[nodiscard]] const perception::FramePerception& fp() const noexcept { return fp_; }

    [[nodiscard]] double now_s() const { return ctx_.clock != nullptr ? ctx_.clock->now_s() : 0.0; }
    [[nodiscard]] double deadline() const noexcept { return deadline_; }
    void set_deadline(double deadline_s) noexcept { deadline_ = deadline_s; }

    void set_extra_stop(std::function<bool()> pred) {
        extra_stop_ = std::move(pred);
        sctx_.is_stopping = [this]() { return stopped(); };
    }

    void set_capture_override(std::function<Result<Image>()> fn) {
        sctx_.capture_frame = std::move(fn);
    }

    [[nodiscard]] bool stopped() const {
        return ctx_.should_stop() ||
               (ctx_.clock != nullptr && ctx_.clock->now_s() >= deadline_) ||
               (extra_stop_ && extra_stop_());
    }

    [[nodiscard]] std::uint64_t next_frame_seq() noexcept {
        if (++frame_seq_ == 0u) frame_seq_ = 1u;
        return frame_seq_;
    }

    [[nodiscard]] std::uint64_t& frame_seq_ref() noexcept { return frame_seq_; }

    perception::FramePerception& reset_frame(const ImageView& view) noexcept {
        fp_.reset_for_frame(view, next_frame_seq());
        return fp_;
    }

    [[nodiscard]] bool has_frame_source() const noexcept {
        return static_cast<bool>(sctx_.capture_frame) || ctx_.frames != nullptr;
    }

    [[nodiscard]] Result<Image> capture_raw() const {
        if (sctx_.capture_frame) return sctx_.capture_frame();
        if (ctx_.frames != nullptr) return ctx_.frames->capture();
        return Result<Image>::failure("missing_frames");
    }

    [[nodiscard]] std::optional<Image> capture_checked(std::string* err_out = nullptr) const {
        if (stopped()) { if (err_out) *err_out = "stopped"; return std::nullopt; }
        if (!has_frame_source()) { if (err_out) *err_out = "missing_frames"; return std::nullopt; }
        auto cap = capture_raw();
        if (!cap.ok() || cap.value.empty()) {
            if (err_out) *err_out = cap.error.empty() ? std::string("empty_frame") : cap.error;
            return std::nullopt;
        }
        if (stopped()) { if (err_out) *err_out = "stopped"; return std::nullopt; }
        return std::move(cap.value);
    }

    // ---- 按需懒持有 L2/网络服务 ----
    [[nodiscard]] services::DialogueService& dialogue() { if (!dialogue_) dialogue_.emplace(); return *dialogue_; }
    [[nodiscard]] services::OverlayGuard& overlay() { if (!overlay_) overlay_.emplace(); return *overlay_; }
    [[nodiscard]] NetworkReconnectGuard& network() { if (!network_) network_.emplace(); return *network_; }
    NetworkReconnectGuard& init_network(const NetworkReconnectConfig& cfg) { network_.emplace(cfg); return *network_; }
    [[nodiscard]] services::ToolService& tool() { if (!tool_) tool_.emplace(); return *tool_; }

    [[nodiscard]] services::AutoEatService& eat() {
        if (!eat_) { eat_.emplace(); sync_eat_backoff_in(); }
        return *eat_;
    }
    services::AutoEatService& init_eat(const services::AutoEatServiceConfig& cfg) {
        eat_.emplace(cfg); sync_eat_backoff_in(); return *eat_;
    }

    void sync_eat_backoff_in() noexcept {
        if (ctx_.food && eat_) eat_->bag_backoff() = ctx_.food->bag_backoff();
    }
    void sync_eat_backoff_out() noexcept {
        if (ctx_.food && eat_) ctx_.food->bag_backoff() = eat_->bag_backoff();
    }

    // 双向同步 ctx.food->bag_backoff() 的只读体力评估与受控进食入口（RAII 保障异常/早退必回写）。
    [[nodiscard]] services::StaminaVerdict evaluate_stamina_synced(
        const services::GuardPolicy& policy, double now_val) {
        services::AutoEatService& svc = eat();
        ScopedBagBackoffSync guard(ctx_, svc);
        return svc.evaluate_stamina(sctx_, fp_, policy, now_val);
    }

    [[nodiscard]] services::AutoEatExecutionResult execute_eat_synced(
        const services::GuardPolicy& policy, double now_val, bool force_attempt = false) {
        services::AutoEatService& svc = eat();
        ScopedBagBackoffSync guard(ctx_, svc);
        auto res = svc.execute_eat(sctx_, fp_, policy, now_val, force_attempt);
        if (ctx_.food != nullptr &&
            (res.outcome == services::EatOutcome::AteRestored ||
             res.outcome == services::EatOutcome::OvereatDismissed)) {
            ctx_.food->record_eat_succeeded(std::isfinite(svc.last_eat_succeeded_s()) && svc.last_eat_succeeded_s() > -1e8
                                                ? svc.last_eat_succeeded_s()
                                                : now_s());
        }
        return res;
    }

    [[nodiscard]] services::AutoEatExecutionResult execute_eat_synced(
        const ImageView& frame, const services::GuardPolicy& policy, double now_val, bool force_attempt = false) {
        reset_frame(frame);
        return execute_eat_synced(policy, now_val, force_attempt);
    }

private:
    struct ScopedBagBackoffSync {
        TaskContext& ctx;
        services::AutoEatService& svc;
        ScopedBagBackoffSync(TaskContext& c, services::AutoEatService& s) noexcept : ctx(c), svc(s) {
            if (ctx.food != nullptr) svc.bag_backoff() = ctx.food->bag_backoff();
        }
        ~ScopedBagBackoffSync() noexcept {
            if (ctx.food != nullptr) ctx.food->bag_backoff() = svc.bag_backoff();
        }
        ScopedBagBackoffSync(const ScopedBagBackoffSync&) = delete;
        ScopedBagBackoffSync& operator=(const ScopedBagBackoffSync&) = delete;
    };

    TaskContext& ctx_;
    services::ServiceContext sctx_{};
    perception::FramePerception fp_{};
    std::uint64_t frame_seq_ = 0;
    double deadline_ = 1e18;
    std::function<bool()> extra_stop_;
    std::optional<services::DialogueService> dialogue_;
    std::optional<services::OverlayGuard> overlay_;
    std::optional<NetworkReconnectGuard> network_;
    std::optional<services::AutoEatService> eat_;
    std::optional<services::ToolService> tool_;
};

// ---- 通用守卫轮询原语（用于中低频 UI/导航等待循环；严禁套用于 30Hz 等咬钩或节拍挑战热循环） ----

enum class FramePollStep : std::uint8_t { Continue = 0, ContinueImmediate, Done, Abort };

enum class FramePollStatus : std::uint8_t {
    Matched = 0, Timeout, Stopped, CaptureFailed, NetworkFatal, OverlayBlocked, Aborted,
};

struct FramePollOptions {
    double timeout_s = 3.0;
    double poll_interval_s = 0.20;
    bool check_network = false;
    double network_interval_s = 2.0;
    bool network_require_visual_hint = true;
    double network_unconditional_ocr_s = 8.0;
    bool dismiss_safe_overlay = false;
    int max_overlay_dismissals = 8;
    VirtualJoystick* stick = nullptr;
    NetworkReconnectGuard* net_guard_override = nullptr;
};

struct FramePollResult {
    FramePollStatus status = FramePollStatus::Timeout;
    Image last_frame;
    int polls = 0;
    int overlays_dismissed = 0;
    int network_recoveries = 0;
    NetworkRecoveryResult network_result{};
    std::string error;

    [[nodiscard]] bool matched() const noexcept { return status == FramePollStatus::Matched; }
};

template <typename OnFrameFn>
[[nodiscard]] inline FramePollResult poll_frame_with_guards(TaskServiceBundle& bundle,
                                                            const FramePollOptions& opts,
                                                            OnFrameFn&& on_frame) {
    FramePollResult res{};
    TaskContext& ctx = bundle.ctx();
    if (bundle.stopped()) {
        res.status = FramePollStatus::Stopped;
        return res;
    }
    if (!bundle.has_frame_source()) {
        res.status = FramePollStatus::CaptureFailed;
        res.error = "missing_frames";
        return res;
    }

    double local_deadline = std::min(bundle.deadline(), bundle.now_s() + std::max(0.0, opts.timeout_s));
    services::GuardPolicy ov_policy = services::GuardPolicy::standard();
    ov_policy.release_joystick_before_act = false;
    services::OverlayEvalOptions ov_opts{};
    ov_opts.check_network_modal = false;
    ov_opts.check_incoming_call = false;

    while (true) {
        if (bundle.stopped()) {
            res.status = FramePollStatus::Stopped;
            return res;
        }
        if (res.polls > 0 && bundle.now_s() >= local_deadline) {
            res.status = FramePollStatus::Timeout;
            return res;
        }
        auto cap = bundle.capture_raw();
        if (!cap.ok() || cap.value.empty()) {
            res.status = FramePollStatus::CaptureFailed;
            res.error = cap.error.empty() ? std::string("empty_frame") : cap.error;
            return res;
        }
        if (bundle.stopped()) {
            res.status = FramePollStatus::Stopped;
            return res;
        }
        res.last_frame = std::move(cap.value);
        ++res.polls;
        bundle.reset_frame(res.last_frame.view());

        if (opts.check_network) {
            NetworkReconnectGuard& active_net =
                (opts.net_guard_override != nullptr) ? *opts.net_guard_override : bundle.network();
            const auto nr = active_net.check_throttled(
                ctx, res.last_frame.view(), opts.stick, opts.network_interval_s,
                opts.network_require_visual_hint, opts.network_unconditional_ocr_s);
            if (nr.outcome != NetworkRecoveryOutcome::Ok) {
                if (nr.recovered()) {
                    ++res.network_recoveries;
                    local_deadline = std::min(bundle.deadline(), local_deadline + std::max(0.0, nr.elapsed_s));
                    if (bundle.now_s() >= local_deadline) {
                        res.status = FramePollStatus::Timeout;
                        return res;
                    }
                    continue;
                }
                res.network_result = nr;
                res.status = nr.is_fatal() ? FramePollStatus::NetworkFatal : FramePollStatus::Stopped;
                res.error = nr.message;
                return res;
            }
        }

        if (opts.dismiss_safe_overlay && ctx.ocr != nullptr && ctx.mapper != nullptr && ctx.touch != nullptr) {
            auto& guard = bundle.overlay();
            const auto verdict = guard.evaluate_overlay(bundle.fp(), bundle.sctx(), ov_policy, bundle.now_s(), ov_opts);
            if (verdict.detected() && verdict.safe_to_act) {
                if (opts.max_overlay_dismissals > 0 && res.overlays_dismissed >= opts.max_overlay_dismissals) {
                    res.status = FramePollStatus::Timeout;
                    return res;
                }
                const auto handled = guard.handle_overlay(bundle.sctx(), bundle.fp(), verdict, ov_policy);
                if (handled.blocked_unsafe || (!handled.cleared && !bundle.stopped())) {
                    res.status = FramePollStatus::OverlayBlocked;
                    res.error = handled.message;
                    return res;
                }
                if (handled.handled) {
                    ++res.overlays_dismissed;
                    if (bundle.now_s() >= local_deadline) {
                        res.status = FramePollStatus::Timeout;
                        return res;
                    }
                    continue;
                }
            }
        }

        using Ret = std::invoke_result_t<OnFrameFn&, const Image&, perception::FramePerception&>;
        FramePollStep step = FramePollStep::Continue;
        if constexpr (std::is_same_v<Ret, bool>) {
            step = on_frame(res.last_frame, bundle.fp()) ? FramePollStep::Done : FramePollStep::Continue;
        } else {
            step = on_frame(res.last_frame, bundle.fp());
        }

        if (step == FramePollStep::Done) {
            res.status = FramePollStatus::Matched;
            return res;
        }
        if (step == FramePollStep::Abort) {
            res.status = FramePollStatus::Aborted;
            return res;
        }
        if (bundle.stopped()) {
            res.status = FramePollStatus::Stopped;
            return res;
        }
        if (bundle.now_s() >= local_deadline) {
            res.status = FramePollStatus::Timeout;
            return res;
        }
        if (step == FramePollStep::ContinueImmediate) continue;
        if (opts.poll_interval_s > 0.0 && ctx.clock != nullptr) {
            const double slice = std::min(opts.poll_interval_s, 0.25);
            if (!common::sleep_interruptible(
                    ctx.clock, opts.poll_interval_s, [&]() { return bundle.stopped(); }, slice)) {
                res.status = FramePollStatus::Stopped;
                return res;
            }
        }
        if (bundle.now_s() >= local_deadline) {
            res.status = FramePollStatus::Timeout;
            return res;
        }
    }
}

// ---- 通用 ROI 灰度模板匹配原语（统一钳位 ROI、缩放方向与 CCoeffNormed 匹配样板） ----

struct RoiTemplateMatch {
    double score = 0.0;
    Rect local_box{}; // 相对钳位后 ROI 的局部框（便于直接 subview 做颜色复核）
    Rect abs_box{};   // 全帧绝对像素框
    Point center{};   // abs_box.center()
};

[[nodiscard]] inline std::optional<RoiTemplateMatch> match_template_in_roi_xy(
    const ImageView& frame,
    const Rect& raw_roi,
    const Image& tpl_gray,
    double scale_x,
    double scale_y,
    double min_score,
    MatchMethod method = MatchMethod::CCoeffNormed,
    const Image* precomputed_crop_gray = nullptr) {
    if (frame.empty() || tpl_gray.empty()) return std::nullopt;
    const Rect roi = raw_roi.clamped(frame.width(), frame.height());
    if (roi.empty()) return std::nullopt;

    Image owned_gray;
    ImageView crop_gray_view{};
    if (precomputed_crop_gray != nullptr && precomputed_crop_gray->width() == roi.w &&
        precomputed_crop_gray->height() == roi.h && precomputed_crop_gray->channels() == 1) {
        crop_gray_view = precomputed_crop_gray->view();
    } else {
        const ImageView crop = frame.subview(roi);
        if (crop.channels() == 1) {
            crop_gray_view = crop;
        } else {
            owned_gray = to_gray8(crop);
            crop_gray_view = owned_gray.view();
        }
    }

    if (!std::isfinite(scale_x) || !std::isfinite(scale_y) || scale_x <= 0.0 || scale_y <= 0.0 ||
        scale_x > 16.0 || scale_y > 16.0) {
        return std::nullopt;
    }
    const double sx = std::max(0.1, scale_x);
    const double sy = std::max(0.1, scale_y);
    Image scaled_tpl;
    ImageView tpl_view = tpl_gray.view();
    if (std::abs(sx - 1.0) >= 0.02 || std::abs(sy - 1.0) >= 0.02) {
        const double raw_tw = static_cast<double>(tpl_gray.width()) * sx;
        const double raw_th = static_cast<double>(tpl_gray.height()) * sy;
        if (raw_tw > static_cast<double>(crop_gray_view.width()) + 1.0 ||
            raw_th > static_cast<double>(crop_gray_view.height()) + 1.0) {
            return std::nullopt;
        }
        const int tw = std::max(2, static_cast<int>(std::lround(raw_tw)));
        const int th = std::max(2, static_cast<int>(std::lround(raw_th)));
        scaled_tpl = resize(tpl_gray.view(), tw, th, (sx < 1.0 || sy < 1.0) ? InterpMode::Area : InterpMode::Bilinear);
        tpl_view = scaled_tpl.view();
    }
    if (tpl_view.empty() || tpl_view.width() > crop_gray_view.width() ||
        tpl_view.height() > crop_gray_view.height()) {
        return std::nullopt;
    }

    const MatchResult mr = match_template_best(crop_gray_view, tpl_view, method);
    if (!mr.valid || mr.score < min_score) return std::nullopt;
    const Rect local_box{mr.location.x, mr.location.y, tpl_view.width(), tpl_view.height()};
    const Rect abs_box{roi.x + local_box.x, roi.y + local_box.y, local_box.w, local_box.h};
    return RoiTemplateMatch{mr.score, local_box, abs_box, abs_box.center()};
}

[[nodiscard]] inline std::optional<RoiTemplateMatch> match_template_in_roi(
    const ImageView& frame,
    const Rect& raw_roi,
    const Image& tpl_gray,
    double eff_scale,
    double min_score,
    MatchMethod method = MatchMethod::CCoeffNormed,
    const Image* precomputed_crop_gray = nullptr) {
    return match_template_in_roi_xy(
        frame, raw_roi, tpl_gray, eff_scale, eff_scale, min_score, method, precomputed_crop_gray);
}

} // namespace petit::detail
