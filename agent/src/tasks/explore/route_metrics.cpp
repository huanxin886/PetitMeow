#include "petit/route_metrics.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <exception>
#include <limits>
#include <utility>

#include "../task_internal.hpp"
#include "petit/nav/pose_estimator.hpp"

namespace petit {
namespace {
thread_local RouteMetrics* current_metrics = nullptr;
std::atomic<std::uint64_t> stall_sequence{1};

void record_metrics_internal_error(const TaskContext& ctx,
                                   std::string_view site,
                                   std::string_view reason) noexcept {
    if (!ctx.log) {
        return;
    }
    try {
        std::string msg = "[warn] RouteMetrics(";
        msg.append(site);
        msg.append("): ");
        msg.append(reason);
        ctx.emit_log(msg);
    } catch (...) {
        // 日志通道自身在 noexcept 观测路径中异常时静默收口，严禁外抛破坏主流程。
        return;
    }
}
constexpr const char* kPhaseNames[] = {
    "fishing", "cast", "navigation", "fish_search", "bite_wait", "reel", "camera_turn", "capture", "inference", "retry", "stall"
};
static_assert(std::size(kPhaseNames) == static_cast<unsigned>(RoutePhase::Count));
constexpr const char* kResultNames[] = {"unknown", "ok", "failed", "timeout", "cancelled", "recovered"};
// [M-06] 放宽至 2.75s，避免低端机或开启 ONNX 推理时单步 >1.75s 反复重置连续停滞计数。
constexpr double kSampleContinuityS = 2.75;
constexpr double kConfirmedStillS = 2.0;
constexpr double kEvidenceCooldownS = 8.0;
constexpr std::uint64_t kLocalOnlyStall = std::numeric_limits<std::uint64_t>::max();
constexpr double kSnapshotIntervalS = 4.0;

std::int64_t elapsed_ms(double start, double end) {
    return static_cast<std::int64_t>(std::clamp((end - start) * 1000.0, 0.0, 86400000.0) + 0.5);
}
} // namespace

bool route_frame_changed(const ImageView& prev, const ImageView& cur) noexcept {
    if (prev.empty() || cur.empty() || prev.width() != cur.width() ||
        prev.height() != cur.height() || prev.channels() != cur.channels()) {
        return false;
    }
    // 避开边缘 HUD，仅抽检中间主画面是否出现足够多的像素差异以排除重复缓存帧。
    const int x0 = cur.width() / 5;
    const int x1 = cur.width() - x0;
    const int ch = std::min(3, cur.channels());
    int changes = 0;
    for (int y = cur.height() / 6; y < cur.height() * 5 / 6; y += 2) {
        for (int x = x0; x < x1; x += 2) {
            const auto* p = prev.ptr(x, y);
            const auto* q = cur.ptr(x, y);
            for (int c = 0; c < ch; ++c) {
                if (std::abs(int(p[c]) - int(q[c])) <= 3) continue;
                if (++changes >= 8) return true;
                break;
            }
        }
    }
    return false;
}

MovementEvidence classify_route_vo(ImageView previous, ImageView current,
                                   const nav::VoObservation& vo) noexcept {
    if (!vo.valid || vo.match_failed || vo.texture_score < 0.15 ||
        vo.inlier_cells < std::max(1, vo.required_inlier_cells) ||
        !std::isfinite(vo.dx_px) || !std::isfinite(vo.dy_px) ||
        !route_frame_changed(previous, current)) return MovementEvidence::Unknown;
    return std::hypot(vo.dx_px, vo.dy_px) < std::max(0.6, current.height() / 600.0)
        ? MovementEvidence::NoProgress : MovementEvidence::Progress;
}

RouteMetrics::RouteMetrics(TaskContext& ctx, std::string_view task)
    : ctx_(ctx), task_(task), previous_(std::exchange(current_metrics, this)) {
    const double t = raw_now();
    if (std::isfinite(t)) max_active_now_ = t;
}

RouteMetrics::~RouteMetrics() noexcept {
    finish_stall(default_result());
    publish_snapshot(true);
    current_metrics = previous_;
}

RouteMetrics* RouteMetrics::active(TaskContext& ctx) noexcept {
    for (auto* p = current_metrics; p; p = p->previous_) {
        if (&p->ctx_ == &ctx) return p;
    }
    return nullptr;
}

RouteMetrics::Span RouteMetrics::measure_active(TaskContext& ctx, RoutePhase phase) noexcept {
    if (auto* p = active(ctx)) return p->measure(phase);
    return {};
}

RouteMetrics::PauseScope RouteMetrics::pause_active(TaskContext& ctx) noexcept {
    if (auto* p = active(ctx)) return p->pause_scope();
    return {};
}

RouteMetrics::Span::Span(RouteMetrics& owner, RoutePhase phase, double started) noexcept
    : owner_(&owner), phase_(phase), started_(started) {}

RouteMetrics::Span::Span(Span&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)), phase_(other.phase_), started_(other.started_) {}

RouteMetrics::Span& RouteMetrics::Span::operator=(Span&& other) noexcept {
    if (this == &other) return *this;
    finish();
    owner_ = std::exchange(other.owner_, nullptr);
    phase_ = other.phase_;
    started_ = other.started_;
    return *this;
}

void RouteMetrics::Span::finish(RouteResult result) noexcept {
    if (auto* p = std::exchange(owner_, nullptr)) {
        if (result == RouteResult::Unknown) result = p->default_result();
        p->record(phase_, started_, p->now(), result);
    }
}

RouteMetrics::PauseScope::PauseScope(RouteMetrics& owner) noexcept : owner_(&owner) {
    owner_->pause();
}

RouteMetrics::PauseScope::PauseScope(PauseScope&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)) {}

RouteMetrics::PauseScope& RouteMetrics::PauseScope::operator=(PauseScope&& other) noexcept {
    if (this == &other) return *this;
    resume();
    owner_ = std::exchange(other.owner_, nullptr);
    return *this;
}

void RouteMetrics::PauseScope::resume() noexcept {
    if (auto* p = std::exchange(owner_, nullptr)) {
        p->resume();
    }
}

RouteMetrics::Span RouteMetrics::measure(RoutePhase phase) noexcept {
    if (!ctx_.log || !ctx_.clock || phase == RoutePhase::Count) return {};
    return {*this, phase, now()};
}

void RouteMetrics::pause() noexcept {
    if (pause_depth_++ == 0) {
        pause_started_ = raw_now();
        if (std::isfinite(pause_started_)) {
            const double active = pause_started_ - paused_total_s_;
            if (!std::isfinite(max_active_now_) || active > max_active_now_) {
                max_active_now_ = active;
            }
        }
    }
}

void RouteMetrics::resume() noexcept {
    if (pause_depth_ == 0) return;
    if (--pause_depth_ == 0) {
        const double t = raw_now();
        if (std::isfinite(t) && std::isfinite(pause_started_)) {
            const double delta = t - pause_started_;
            if (delta > 0.0) paused_total_s_ += delta;
        }
    }
}

RouteMetrics::PauseScope RouteMetrics::pause_scope() noexcept {
    return PauseScope(*this);
}

void RouteMetrics::deduct_pause_s(double seconds) noexcept {
    // 暂停作用域内已有 pause/resume 冻结时钟，忽略外部扣减防止双重扣减；
    // 非暂停态下按活跃时钟单调高水位钳制，防止超额扣减导致 now() 倒流丢弃 Span 或误断停滞链。
    if (pause_depth_ > 0 || !std::isfinite(seconds) || seconds <= 0.0) return;
    const double raw = raw_now();
    if (!std::isfinite(raw)) return;
    const double current_active = raw - paused_total_s_;
    const double floor_active = std::isfinite(max_active_now_) ? max_active_now_ : current_active;
    const double headroom = std::max(0.0, current_active - floor_active);
    const double clamped = std::min(seconds, headroom);
    if (clamped > 0.0) paused_total_s_ += clamped;
}

double RouteMetrics::paused_s() const noexcept {
    double total = paused_total_s_;
    if (pause_depth_ > 0) {
        const double t = raw_now();
        if (std::isfinite(t) && std::isfinite(pause_started_) && t > pause_started_) {
            total += (t - pause_started_);
        }
    }
    return total;
}

double RouteMetrics::raw_now() const noexcept {
    try {
        if (ctx_.clock) return ctx_.clock->now_s();
    } catch (const std::exception& e) {
        record_metrics_internal_error(ctx_, "raw_now", e.what());
    } catch (...) {
        record_metrics_internal_error(ctx_, "raw_now", "unknown exception");
    }
    return std::numeric_limits<double>::quiet_NaN();
}

double RouteMetrics::now() const noexcept {
    const double base = (pause_depth_ > 0) ? pause_started_ : raw_now();
    if (!std::isfinite(base)) return std::numeric_limits<double>::quiet_NaN();
    const double active = base - paused_total_s_;
    if (std::isfinite(max_active_now_) && active < max_active_now_) {
        return max_active_now_;
    }
    max_active_now_ = active;
    return active;
}

RouteResult RouteMetrics::default_result() const noexcept {
    if (std::uncaught_exceptions()) return RouteResult::Failed;
    try {
        if (ctx_.should_stop()) return RouteResult::Cancelled;
    } catch (const std::exception& e) {
        record_metrics_internal_error(ctx_, "default_result", e.what());
    } catch (...) {
        record_metrics_internal_error(ctx_, "default_result", "unknown exception");
    }
    return RouteResult::Unknown;
}

void RouteMetrics::record(RoutePhase phase, double start, double end, RouteResult result, bool publish) noexcept {
    if (!std::isfinite(start) || !std::isfinite(end)) return;
    if (end < start) {
        if (start - end <= 1e-6) {
            end = start;
        } else {
            return;
        }
    }
    const auto ms = elapsed_ms(start, end);
    auto& stat = stats_[static_cast<unsigned>(phase)];
    if (stat.count >= 1000000) return;
    stat.ms += ms;
    stat.max_ms = std::max(stat.max_ms, ms);
    ++stat.count;
    if (result == RouteResult::Failed || result == RouteResult::Timeout || result == RouteResult::Cancelled)
        ++stat.unsuccessful;
    last_result_ = result;
    last_phase_ = phase;
    dirty_ = true;
    if (publish) publish_snapshot(false);
}

JsonValue RouteMetrics::counters_json() const {
    auto counters = JsonValue::object();
    for (unsigned i = 0; i < stats_.size(); ++i) {
        const auto& stat = stats_[i];
        if (!stat.count) continue;
        const std::string phase{kPhaseNames[i]};
        counters.set(phase + "_ms", stat.ms);
        counters.set(phase + "_max_ms", stat.max_ms);
        counters.set(phase + "_count", stat.count);
        if (stat.unsuccessful) counters.set(phase + "_unsuccessful", stat.unsuccessful);
    }
    if (unknown_observations_) counters.set("movement_unknown_count", static_cast<int>(unknown_observations_));
    return counters;
}

void RouteMetrics::publish_snapshot(bool force) noexcept {
    if ((!dirty_ && (!force || published_at_ == -1e10)) || !ctx_.log) return;
    const auto t = now();
    if (!force && t - published_at_ < kSnapshotIntervalS) return;
    try {
        auto payload = JsonValue::object();
        payload.set("task", task_);
        payload.set("event", "route_phase_snapshot");
        payload.set("route_phase", kPhaseNames[static_cast<unsigned>(last_phase_)]);
        payload.set("route_result", kResultNames[static_cast<unsigned>(last_result_)]);
        payload.set("route_final", force);
        payload.set("counters", counters_json());
        detail::emit_metric_json(ctx_, payload);
        dirty_ = false;
        published_at_ = t;
    } catch (const std::exception& e) {
        record_metrics_internal_error(ctx_, "publish_snapshot", e.what());
    } catch (...) {
        record_metrics_internal_error(ctx_, "publish_snapshot", "unknown exception");
    }
}

void RouteMetrics::observe_movement(MovementEvidence evidence, ImageView) noexcept {
    const auto t = now();
    if (!std::isfinite(t) || !ctx_.log) return;
    if (evidence != MovementEvidence::NoProgress) {
        still_observations_ = 0;
        if (evidence == MovementEvidence::Unknown && unknown_observations_ < 1000000) {
            ++unknown_observations_;
            dirty_ = true;
        }
        if (stall_id_ && stall_reason_ == StallReason::MovementNoProgress) {
            finish_stall(evidence == MovementEvidence::Progress ? RouteResult::Recovered : default_result());
        }
        return;
    }
    const auto gap = t - last_observation_;
    if (still_observations_ == 0 || gap <= 0 || gap > kSampleContinuityS) {
        if (stall_id_ && stall_reason_ == StallReason::MovementNoProgress) finish_stall(default_result());
        still_since_ = t;
        still_observations_ = 1;
    } else if (still_observations_ < 3) {
        ++still_observations_;
    }
    last_observation_ = t;
    if (stall_id_ && stall_reason_ == StallReason::MovementNoProgress) stall_last_evidence_ = t;
    if (still_observations_ >= 3 && t - still_since_ >= kConfirmedStillS) {
        begin_stall(StallReason::MovementNoProgress, still_since_, t);
    }
}

void RouteMetrics::end_reel(RouteResult result) noexcept {
    refused_presses_ = 0;
    if (stall_id_ && stall_reason_ == StallReason::ReelNoProgress) finish_stall(result);
}

void RouteMetrics::observe_reel_press(bool accepted, ImageView cue) noexcept {
    if (!ctx_.log) return;
    if (accepted) {
        end_reel(RouteResult::Recovered);
        return;
    }
    const double t = now();
    if (!std::isfinite(t) || cue.empty() || cue.channels() < 3) {
        end_reel(RouteResult::Unknown);
        return;
    }
    // 粗粒度本地采样签名仅用于校验帧新鲜度，绝不随任何协议字段发出。
    std::uint32_t signature = 2166136261u;
    for (int y = 0; y < cue.height(); y += std::max(1, cue.height() / 16)) {
        for (int x = 0; x < cue.width(); x += std::max(1, cue.width() / 32)) {
            const auto* p = cue.ptr(x, y);
            for (int i = 0; i < 3; ++i) signature = (signature ^ p[i]) * 16777619u;
        }
    }
    if (refused_presses_ && (t <= last_refused_ || t - last_refused_ > 0.75 ||
                             signature == last_reel_signature_)) {
        end_reel(RouteResult::Unknown);
    }
    if (!refused_presses_) refused_since_ = t;
    last_refused_ = t;
    last_reel_signature_ = signature;
    if (refused_presses_ < 4) ++refused_presses_;
    if (refused_presses_ >= 4 && t - refused_since_ >= kConfirmedStillS) {
        begin_stall(StallReason::ReelNoProgress, refused_since_, t);
        if (stall_id_ && stall_reason_ == StallReason::ReelNoProgress) stall_last_evidence_ = t;
    }
}

void RouteMetrics::begin_stall(StallReason reason, double start, double t) noexcept {
    if (stall_id_ || !ctx_.log) return;
    stall_since_ = start;
    stall_last_evidence_ = t;
    stall_reason_ = reason;
    if (t - last_recovery_ < kEvidenceCooldownS) {
        stall_id_ = kLocalOnlyStall;
    } else {
        stall_id_ = stall_sequence.fetch_add(1, std::memory_order_relaxed);
        emit_stall(true, RouteResult::Unknown);
    }
}

void RouteMetrics::finish_stall(RouteResult result) noexcept {
    if (!stall_id_) return;
    record(RoutePhase::Stall, stall_since_, stall_last_evidence_, result, false);
    if (stall_id_ != kLocalOnlyStall) {
        publish_snapshot(false);
        emit_stall(false, result);
        last_recovery_ = now();
    }
    stall_id_ = 0;
    still_observations_ = 0;
    publish_snapshot(false);
}

void RouteMetrics::emit_stall(bool begin, RouteResult result) noexcept {
    try {
        auto payload = JsonValue::object();
        payload.set("task", task_);
        payload.set("event", begin ? "route_stall_begin" : "route_stall_end");
        payload.set("stall_id", std::to_string(stall_id_));
        payload.set("stall_reason", stall_reason_ == StallReason::MovementNoProgress
            ? "movement_no_progress" : "reel_no_progress");
        if (!begin) {
            payload.set("counters", counters_json());
            payload.set("stall_duration_ms", std::to_string(elapsed_ms(stall_since_, stall_last_evidence_)));
            payload.set("stall_result", kResultNames[static_cast<unsigned>(result)]);
        }
        detail::emit_metric_json(ctx_, payload);
    } catch (const std::exception& e) {
        record_metrics_internal_error(ctx_, "emit_stall", e.what());
    } catch (...) {
        record_metrics_internal_error(ctx_, "emit_stall", "unknown exception");
    }
}

} // namespace petit
