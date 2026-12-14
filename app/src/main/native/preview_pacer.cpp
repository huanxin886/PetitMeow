#include "preview_pacer.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace petit::preview {

namespace {

// Supported physical display refresh range: 24 Hz to 240 Hz.
constexpr double kMinDisplayRefreshHz = 24.0;
constexpr double kMaxDisplayRefreshHz = 240.0;
constexpr int64_t kMinDisplayPeriodNs = 4166666LL;
constexpr int64_t kMaxDisplayPeriodNs = 41666667LL;

// Valid per-frame source interval lower bound (~250 fps upper limit).
constexpr int64_t kMinSourcePeriodNs = 4000000LL;

// Fallback defaults when config fields are left non-positive.
constexpr int64_t kDefaultMaxHoldNs = 25000000LL;
constexpr int64_t kDefaultStreamGapResetNs = 150000000LL;
constexpr int64_t kDefaultSafetyMarginNs = 1000000LL;

// Pull phase back by one VSync after this many consecutive over-held frames
// so temporary slow callbacks cannot leave permanent multi-VSync latency behind.
constexpr int32_t kOverheldPullbackThreshold = 3;

bool IsValidDisplayPeriodNs(int64_t period_ns) {
    return period_ns >= kMinDisplayPeriodNs && period_ns <= kMaxDisplayPeriodNs;
}

bool HasExplicitDisplayConfig(const PacerConfig &config) {
    // NaN comparisons are false; explicitly treat NaN refresh_hz as invalid explicit input.
    return config.display_period_ns != kUnknownInt64 ||
           std::isnan(config.display_refresh_hz) ||
           config.display_refresh_hz != 0.0;
}

int64_t ResolveConfigDisplayPeriodNs(const PacerConfig &config) {
    if (config.display_period_ns != kUnknownInt64) {
        return IsValidDisplayPeriodNs(config.display_period_ns) ? config.display_period_ns
                                                                : kUnknownInt64;
    }
    if (std::isfinite(config.display_refresh_hz) &&
        config.display_refresh_hz >= kMinDisplayRefreshHz &&
        config.display_refresh_hz <= kMaxDisplayRefreshHz) {
        const int64_t period_ns =
            static_cast<int64_t>(std::llround(1000000000.0 / config.display_refresh_hz));
        return IsValidDisplayPeriodNs(period_ns) ? period_ns : kUnknownInt64;
    }
    return kUnknownInt64;
}

bool DisplayPeriodChangedSignificantly(int64_t old_period_ns, int64_t new_period_ns) {
    if (old_period_ns <= 0 || new_period_ns <= 0) {
        return old_period_ns != new_period_ns;
    }
    const int64_t diff = std::llabs(new_period_ns - old_period_ns);
    // 2% relative threshold avoids thrashing on 59.94 vs 60.00 Hz jitter while
    // immediately catching 60/90/120/144 Hz refresh rate transitions.
    return diff * 50 > old_period_ns;
}

int64_t FloorDiv(int64_t num, int64_t den) {
    const int64_t q = num / den;
    const int64_t r = num % den;
    return (r != 0 && ((r < 0) != (den < 0))) ? (q - 1) : q;
}

int64_t CeilDiv(int64_t num, int64_t den) {
    const int64_t q = num / den;
    const int64_t r = num % den;
    return (r != 0 && ((r > 0) == (den > 0))) ? (q + 1) : q;
}

int64_t SnapUpToGrid(int64_t target_ns, int64_t grid_ref_ns, int64_t step_ns) {
    return grid_ref_ns + CeilDiv(target_ns - grid_ref_ns, step_ns) * step_ns;
}

int64_t SnapNearestToGrid(int64_t target_ns, int64_t grid_ref_ns, int64_t step_ns) {
    return grid_ref_ns + FloorDiv(target_ns - grid_ref_ns + step_ns / 2, step_ns) * step_ns;
}

int64_t ComputeSwapVsyncs(int64_t source_period_ns,
                          int64_t display_period_ns,
                          int64_t max_cadence_ns) {
    if (source_period_ns <= 0 || display_period_ns <= 0) {
        return 1;
    }
    // Biased floor prevents non-divisible pairs (e.g. 60 fps on 90 Hz -> 1.5,
    // 24 fps on 60 Hz -> 2.5) from rounding up and throttling real frames,
    // while tolerating small clock skew on exact multiples (30 fps @ 60/90/120 Hz).
    const double ratio =
        static_cast<double>(source_period_ns) / static_cast<double>(display_period_ns);
    int64_t vsyncs = static_cast<int64_t>(std::floor(ratio + 0.15));
    if (vsyncs < 1) {
        vsyncs = 1;
    }
    const int64_t max_vsyncs = std::max<int64_t>(1, max_cadence_ns / display_period_ns);
    return std::min(vsyncs, max_vsyncs);
}

DropReason ClassifyEpochMismatch(const FrameIdentity &candidate, const FrameIdentity &active) {
    if (candidate.run_id != active.run_id ||
        candidate.display_generation != active.display_generation) {
        return DropReason::kStaleGeneration;
    }
    if (candidate.surface_epoch != active.surface_epoch) {
        return DropReason::kStaleSurfaceEpoch;
    }
    if (candidate.mode_epoch != active.mode_epoch) {
        return DropReason::kStaleModeEpoch;
    }
    return DropReason::kNone;
}

}  // namespace

RealFramePacer::RealFramePacer(PacerConfig config) {
    SetConfig(config);
}

void RealFramePacer::SetConfig(const PacerConfig &config) {
    const bool was_enabled = config_.enabled;
    const int64_t old_period_ns = active_display_period_ns_;
    config_ = config;

    if (!config_.enabled) {
        Reset(ResetTrigger::kDisabled, kUnknownInt64);
        return;
    }

    const int64_t configured_period_ns = ResolveConfigDisplayPeriodNs(config_);
    if (!was_enabled) {
        ClearAllState(/*clear_display_period=*/true);
        active_display_period_ns_ = configured_period_ns;
        return;
    }

    if (configured_period_ns != kUnknownInt64) {
        if (old_period_ns != kUnknownInt64 &&
            DisplayPeriodChangedSignificantly(old_period_ns, configured_period_ns)) {
            ResetScheduleOnly();
        }
        active_display_period_ns_ = configured_period_ns;
    } else if (HasExplicitDisplayConfig(config_)) {
        if (old_period_ns != kUnknownInt64) {
            ResetScheduleOnly();
        }
        active_display_period_ns_ = kUnknownInt64;
    } else if (old_period_ns != kUnknownInt64) {
        // Explicit period removed; next Evaluate may re-learn from VSync timestamps.
        ResetScheduleOnly();
        active_display_period_ns_ = kUnknownInt64;
    }
}

const PacerConfig &RealFramePacer::GetConfig() const {
    return config_;
}

void RealFramePacer::Reset(ResetTrigger trigger, int64_t now_monotonic_ns) {
    (void) now_monotonic_ns;
    switch (trigger) {
        case ResetTrigger::kNone:
            return;
        case ResetTrigger::kDisabled:
        case ResetTrigger::kShutdown:
            ClearAllState(/*clear_display_period=*/true);
            return;
        case ResetTrigger::kDisplayGenerationChanged:
        case ResetTrigger::kSurfaceDetachOrSwap:
        case ResetTrigger::kModeEpochChanged:
            ClearAllState(/*clear_display_period=*/false);
            active_display_period_ns_ =
                config_.enabled ? ResolveConfigDisplayPeriodNs(config_) : kUnknownInt64;
            return;
        case ResetTrigger::kBlank:
            ResetScheduleOnly();
            ClearSourcePeriodEstimator();
            touch_preempt_active_ = false;
            return;
        case ResetTrigger::kStreamGapOrStall:
            ResetScheduleOnly();
            ClearSourcePeriodEstimator();
            return;
        case ResetTrigger::kTouchPreempt:
            ResetScheduleOnly();
            touch_preempt_active_ = true;
            return;
        case ResetTrigger::kRefreshRateChanged:
            ResetScheduleOnly();
            active_display_period_ns_ =
                config_.enabled ? ResolveConfigDisplayPeriodNs(config_) : kUnknownInt64;
            return;
    }
}

PacerDecision RealFramePacer::Evaluate(const PacerInput &input) {
    PacerDecision decision{};

    // 1. Control events (stop/detach/blank) always preempt any pending wait immediately.
    if (input.detach_or_stop_pending) {
        if (config_.enabled) {
            Reset(ResetTrigger::kSurfaceDetachOrSwap, input.now_monotonic_ns);
        } else {
            Reset(ResetTrigger::kDisabled, input.now_monotonic_ns);
        }
        decision.action = PacerAction::kReset;
        decision.drop_reason = DropReason::kDrainOrShutdown;
        decision.effective_mode = PreviewMode::kPassthroughOff;
        decision.effective_reason =
            config_.enabled ? ActiveModeReason::kSurfaceDetached : ActiveModeReason::kDefaultOff;
        decision.wake_immediately = true;
        return decision;
    }

    if (input.blank_pending) {
        if (config_.enabled) {
            Reset(ResetTrigger::kBlank, input.now_monotonic_ns);
        }
        decision.action = PacerAction::kReset;
        decision.drop_reason = DropReason::kBlankRequested;
        decision.effective_mode = PreviewMode::kPassthroughOff;
        decision.effective_reason = config_.enabled ? ActiveModeReason::kDebugSwitchEnabled
                                                    : ActiveModeReason::kDefaultOff;
        decision.wake_immediately = true;
        return decision;
    }

    // 2. Default OFF passthrough mode: stateless, zero active state, immediate presentation.
    if (!config_.enabled) {
        decision.effective_mode = PreviewMode::kPassthroughOff;
        decision.effective_reason = ActiveModeReason::kDefaultOff;
        if (!input.has_candidate) {
            decision.action = PacerAction::kWaitForFrame;
            return decision;
        }
        const DropReason drop = ValidateCandidate(input, /*check_history=*/false);
        if (drop != DropReason::kNone) {
            decision.action = PacerAction::kDropCandidate;
            decision.drop_reason = drop;
            decision.wake_immediately = true;
            return decision;
        }
        decision.action = PacerAction::kPresentNow;
        decision.target_present_monotonic_ns = input.now_monotonic_ns;
        decision.accepted_capture_seq = input.candidate.id.capture_seq;
        decision.wake_immediately = true;
        return decision;
    }

    // 3. Detect epoch transitions (run_id / display_generation / surface_epoch / mode_epoch).
    if (has_active_epoch_ && !SameEpoch(active_epoch_, input.active_epoch)) {
        const bool gen_changed =
            active_epoch_.run_id != input.active_epoch.run_id ||
            active_epoch_.display_generation != input.active_epoch.display_generation;
        const bool surface_changed =
            active_epoch_.surface_epoch != input.active_epoch.surface_epoch;
        const ResetTrigger trigger =
            gen_changed ? ResetTrigger::kDisplayGenerationChanged
                        : (surface_changed ? ResetTrigger::kSurfaceDetachOrSwap
                                           : ResetTrigger::kModeEpochChanged);
        Reset(trigger, input.now_monotonic_ns);
        active_epoch_ = input.active_epoch;
        has_active_epoch_ = true;

        if (!input.has_candidate) {
            decision.action = PacerAction::kReset;
            decision.drop_reason = DropReason::kNone;
            decision.effective_mode = PreviewMode::kPassthroughOff;
            decision.effective_reason = gen_changed ? ActiveModeReason::kGenerationChanged
                                                    : (surface_changed
                                                           ? ActiveModeReason::kSurfaceDetached
                                                           : ActiveModeReason::kDebugSwitchEnabled);
            decision.wake_immediately = true;
            return decision;
        }
    } else if (!has_active_epoch_) {
        active_epoch_ = input.active_epoch;
        has_active_epoch_ = true;
    }

    // 4. Resolve active display refresh period dynamically without hardcoding 16.67 ms.
    const int64_t display_period_ns = ResolveEffectiveDisplayPeriodNs(input);
    const bool refresh_supported = display_period_ns != kUnknownInt64;

    // 5. Touch preemption: immediately cancel waits and pass valid real frames straight through.
    if (input.touch_active) {
        const bool was_waiting = pending_deadline_ns_ != kUnknownInt64;
        if (was_waiting || !touch_preempt_active_) {
            ResetScheduleOnly();
        }
        touch_preempt_active_ = true;

        decision.effective_mode = PreviewMode::kPassthroughOff;
        decision.effective_reason = ActiveModeReason::kTouchPreempted;

        if (!input.has_candidate) {
            if (was_waiting) {
                decision.action = PacerAction::kReset;
                decision.drop_reason = DropReason::kTouchPreemptCancel;
                decision.wake_immediately = true;
            } else {
                decision.action = PacerAction::kWaitForFrame;
            }
            return decision;
        }

        const DropReason drop = ValidateCandidate(input, /*check_history=*/true);
        if (drop != DropReason::kNone) {
            decision.action = PacerAction::kDropCandidate;
            decision.drop_reason = drop;
            decision.wake_immediately = (drop != DropReason::kDuplicateFrameNoNewImage);
            return decision;
        }

        return CommitPresentNow(PreviewMode::kPassthroughOff, ActiveModeReason::kTouchPreempted,
                                input.candidate.id.capture_seq, input.now_monotonic_ns,
                                /*wake_immediately=*/true, /*was_overheld=*/false,
                                /*pulled_back=*/false);
    }

    if (touch_preempt_active_) {
        touch_preempt_active_ = false;
        ResetScheduleOnly();
    }

    // 6. No new candidate: never repeat-swap the previous frame.
    if (!input.has_candidate) {
        pending_deadline_ns_ = kUnknownInt64;
        decision.action = PacerAction::kWaitForFrame;
        decision.effective_mode =
            refresh_supported ? PreviewMode::kRealFramePacing : PreviewMode::kPassthroughOff;
        decision.effective_reason = refresh_supported ? ActiveModeReason::kDebugSwitchEnabled
                                                      : ActiveModeReason::kRefreshRateUnsupported;
        return decision;
    }

    // 7. Candidate validity, epoch, duplicate, and strict monotonicity checks.
    const DropReason drop = ValidateCandidate(input, /*check_history=*/true);
    if (drop != DropReason::kNone) {
        pending_deadline_ns_ = kUnknownInt64;
        decision.action = PacerAction::kDropCandidate;
        decision.drop_reason = drop;
        decision.effective_mode =
            refresh_supported ? PreviewMode::kRealFramePacing : PreviewMode::kPassthroughOff;
        decision.effective_reason = refresh_supported ? ActiveModeReason::kDebugSwitchEnabled
                                                      : ActiveModeReason::kRefreshRateUnsupported;
        decision.wake_immediately = (drop != DropReason::kDuplicateFrameNoNewImage);
        return decision;
    }

    // 8. Unsupported or unavailable refresh rate: fall back to immediate passthrough.
    if (!refresh_supported) {
        ResetScheduleOnly();
        return CommitPresentNow(PreviewMode::kPassthroughOff,
                                ActiveModeReason::kRefreshRateUnsupported,
                                input.candidate.id.capture_seq, input.now_monotonic_ns,
                                /*wake_immediately=*/true, /*was_overheld=*/false,
                                /*pulled_back=*/false);
    }

    // 9. Detect long stream stall / gap and reset pacing schedule while keeping monotonic guards.
    const int64_t stream_gap_ns = EffectiveStreamGapResetNs();
    if (has_presented_) {
        const bool local_gap = last_presented_monotonic_ns_ != kUnknownInt64 &&
                               input.now_monotonic_ns - last_presented_monotonic_ns_ >
                                   stream_gap_ns;
        const bool source_gap = input.candidate.source_timestamp_ns != kUnknownInt64 &&
                                last_presented_source_ts_ns_ != kUnknownInt64 &&
                                input.candidate.source_timestamp_ns - last_presented_source_ts_ns_ >
                                    stream_gap_ns;
        if (local_gap || source_gap) {
            Reset(ResetTrigger::kStreamGapOrStall, input.now_monotonic_ns);
        }
    }

    // Track first observation time of this candidate for bounded hold accounting.
    if (first_seen_capture_seq_ != input.candidate.id.capture_seq) {
        first_seen_capture_seq_ = input.candidate.id.capture_seq;
        first_seen_monotonic_ns_ = input.now_monotonic_ns;
    }
    int64_t arrival_ns = first_seen_monotonic_ns_;
    if (input.candidate.acquire_monotonic_ns != kUnknownInt64 &&
        input.candidate.acquire_monotonic_ns <= input.now_monotonic_ns) {
        arrival_ns = std::min(arrival_ns, input.candidate.acquire_monotonic_ns);
    } else if (input.candidate.enqueue_monotonic_ns != kUnknownInt64 &&
               input.candidate.enqueue_monotonic_ns <= input.now_monotonic_ns) {
        arrival_ns = std::min(arrival_ns, input.candidate.enqueue_monotonic_ns);
    }

    const int64_t margin_ns = EffectiveSafetyMarginNs(display_period_ns);
    const int64_t max_hold_ns = EffectiveMaxHoldNs();
    const bool has_vsync = input.next_vsync_monotonic_ns != kUnknownInt64 ||
                           input.last_vsync_monotonic_ns != kUnknownInt64;
    const int64_t vsync_ref_ns = (input.next_vsync_monotonic_ns != kUnknownInt64)
                                     ? input.next_vsync_monotonic_ns
                                     : input.last_vsync_monotonic_ns;

    decision.effective_mode = PreviewMode::kRealFramePacing;
    decision.effective_reason = ActiveModeReason::kDebugSwitchEnabled;
    decision.accepted_capture_seq = input.candidate.id.capture_seq;

    // 10. Determine effective source cadence (measured median, or provisional first delta).
    int64_t source_period_ns = estimated_source_period_ns_;
    if (source_period_ns == kUnknownInt64 && has_presented_ &&
        input.candidate.source_timestamp_ns != kUnknownInt64 &&
        last_presented_source_ts_ns_ != kUnknownInt64) {
        const int64_t seq_delta = input.candidate.id.capture_seq - last_presented_capture_seq_;
        const int64_t raw_delta =
            input.candidate.source_timestamp_ns - last_presented_source_ts_ns_;
        if (seq_delta > 0 && raw_delta > 0 && raw_delta <= stream_gap_ns) {
            const int64_t per_frame = raw_delta / seq_delta;
            if (per_frame >= kMinSourcePeriodNs) {
                source_period_ns = per_frame;
            }
        }
    }

    // First frame of an epoch / post-reset anchor presents immediately without waiting.
    if (!has_presented_ || last_target_present_ns_ == kUnknownInt64 ||
        source_period_ns == kUnknownInt64) {
        const int64_t target_present_ns =
            has_vsync ? SnapUpToGrid(input.now_monotonic_ns + margin_ns, vsync_ref_ns,
                                     display_period_ns)
                      : input.now_monotonic_ns;
        return CommitPresentNow(PreviewMode::kRealFramePacing,
                                ActiveModeReason::kDebugSwitchEnabled,
                                input.candidate.id.capture_seq, target_present_ns,
                                /*wake_immediately=*/true, /*was_overheld=*/false,
                                /*pulled_back=*/false);
    }

    const int64_t swap_vsyncs =
        ComputeSwapVsyncs(source_period_ns, display_period_ns, stream_gap_ns);
    const int64_t cadence_ns = swap_vsyncs * display_period_ns;
    const int64_t max_deadline_ns = arrival_ns + max_hold_ns;

    if (has_vsync) {
        const int64_t earliest_vsync_ns =
            SnapUpToGrid(input.now_monotonic_ns + margin_ns, vsync_ref_ns, display_period_ns);
        const int64_t earliest_at_arrival_ns =
            SnapUpToGrid(arrival_ns + margin_ns, vsync_ref_ns, display_period_ns);
        int64_t ideal_present_ns =
            SnapNearestToGrid(last_target_present_ns_ + cadence_ns, vsync_ref_ns,
                              display_period_ns);
        if (ideal_present_ns < last_target_present_ns_ + display_period_ns) {
            ideal_present_ns = last_target_present_ns_ + display_period_ns;
        }

        bool pulled_back = false;
        if (consecutive_overheld_frames_ >= kOverheldPullbackThreshold &&
            ideal_present_ns - display_period_ns >= earliest_vsync_ns &&
            ideal_present_ns - display_period_ns > last_target_present_ns_) {
            ideal_present_ns -= display_period_ns;
            pulled_back = true;
        }

        if (ideal_present_ns <= earliest_vsync_ns) {
            const int64_t held_ns = input.now_monotonic_ns - arrival_ns;
            const bool overheld =
                !pulled_back &&
                (earliest_vsync_ns - earliest_at_arrival_ns >= display_period_ns) &&
                (held_ns >= (display_period_ns * 3) / 4);
            return CommitPresentNow(PreviewMode::kRealFramePacing,
                                    ActiveModeReason::kDebugSwitchEnabled,
                                    input.candidate.id.capture_seq, earliest_vsync_ns,
                                    /*wake_immediately=*/false, overheld, pulled_back);
        }

        int64_t target_present_ns = ideal_present_ns;
        // Submit only after the previous VSync boundary so SurfaceFlinger latches
        // at target_present_ns rather than one refresh cycle early.
        int64_t submit_open_ns = target_present_ns - display_period_ns + margin_ns;
        if (submit_open_ns > max_deadline_ns) {
            submit_open_ns = max_deadline_ns;
            target_present_ns =
                SnapUpToGrid(submit_open_ns + margin_ns, vsync_ref_ns, display_period_ns);
        }

        if (input.now_monotonic_ns >= submit_open_ns) {
            const int64_t held_ns = input.now_monotonic_ns - arrival_ns;
            const bool overheld =
                !pulled_back && (target_present_ns - earliest_at_arrival_ns >= display_period_ns) &&
                (held_ns >= (display_period_ns * 3) / 4);
            return CommitPresentNow(PreviewMode::kRealFramePacing,
                                    ActiveModeReason::kDebugSwitchEnabled,
                                    input.candidate.id.capture_seq, target_present_ns,
                                    /*wake_immediately=*/false, overheld, pulled_back);
        }

        return CommitWaitUntil(input.candidate.id.capture_seq, target_present_ns, submit_open_ns);
    }

    // No external VSync timestamps available: pace against the accumulated phase grid.
    int64_t ideal_present_ns = last_target_present_ns_ + cadence_ns;
    bool pulled_back = false;
    if (consecutive_overheld_frames_ >= kOverheldPullbackThreshold &&
        ideal_present_ns - display_period_ns >= input.now_monotonic_ns &&
        ideal_present_ns - display_period_ns > last_target_present_ns_) {
        ideal_present_ns -= display_period_ns;
        pulled_back = true;
    }

    int64_t submit_at_ns = ideal_present_ns - margin_ns;
    // Without external VSync latching, bound per-frame software hold to one
    // dynamic display refresh period so added latency never exceeds 1 VSync.
    const int64_t no_vsync_max_deadline_ns =
        arrival_ns + std::min(max_hold_ns, display_period_ns);
    if (submit_at_ns > no_vsync_max_deadline_ns) {
        submit_at_ns = no_vsync_max_deadline_ns;
        ideal_present_ns = submit_at_ns + margin_ns;
    }

    if (input.now_monotonic_ns >= submit_at_ns) {
        const int64_t target_present_ns = std::max(ideal_present_ns, input.now_monotonic_ns);
        const int64_t held_ns = input.now_monotonic_ns - arrival_ns;
        const bool overheld = !pulled_back && (held_ns >= (display_period_ns * 3) / 4);
        return CommitPresentNow(PreviewMode::kRealFramePacing,
                                ActiveModeReason::kDebugSwitchEnabled,
                                input.candidate.id.capture_seq, target_present_ns,
                                /*wake_immediately=*/false, overheld, pulled_back);
    }

    return CommitWaitUntil(input.candidate.id.capture_seq, ideal_present_ns, submit_at_ns);
}

void RealFramePacer::NotifyPresented(const CandidateFrameMeta &frame,
                                     int64_t presented_monotonic_ns) {
    if (!config_.enabled || !frame.valid || frame.id.capture_seq == kUnknownInt64) {
        return;
    }

    if (has_active_epoch_ && !SameEpoch(active_epoch_, frame.id)) {
        return;
    }
    if (!has_active_epoch_) {
        active_epoch_ = frame.id;
        has_active_epoch_ = true;
    }

    const int64_t stream_gap_ns = EffectiveStreamGapResetNs();
    if (has_presented_) {
        const int64_t seq_delta = frame.id.capture_seq - last_presented_capture_seq_;
        if (seq_delta > 0) {
            int64_t raw_delta_ns = kUnknownInt64;
            if (frame.source_timestamp_ns != kUnknownInt64 &&
                last_presented_source_ts_ns_ != kUnknownInt64) {
                raw_delta_ns = frame.source_timestamp_ns - last_presented_source_ts_ns_;
            } else if (frame.acquire_monotonic_ns != kUnknownInt64 &&
                       last_presented_acquire_ns_ != kUnknownInt64) {
                raw_delta_ns = frame.acquire_monotonic_ns - last_presented_acquire_ns_;
            } else if (last_presented_monotonic_ns_ != kUnknownInt64) {
                raw_delta_ns = presented_monotonic_ns - last_presented_monotonic_ns_;
            }

            if (raw_delta_ns > 0 && raw_delta_ns <= stream_gap_ns) {
                const int64_t per_frame_ns = raw_delta_ns / seq_delta;
                if (per_frame_ns >= kMinSourcePeriodNs) {
                    RecordSourceIntervalSample(per_frame_ns);
                }
            }
        }
    }

    has_presented_ = true;
    last_presented_capture_seq_ = frame.id.capture_seq;
    last_presented_source_ts_ns_ = frame.source_timestamp_ns;
    last_presented_acquire_ns_ = frame.acquire_monotonic_ns;
    last_presented_monotonic_ns_ = presented_monotonic_ns;

    if (last_evaluated_capture_seq_ == frame.id.capture_seq &&
        last_evaluated_target_present_ns_ != kUnknownInt64) {
        const int64_t max_drift_ns =
            (active_display_period_ns_ > 0) ? active_display_period_ns_ : kDefaultMaxHoldNs;
        if (presented_monotonic_ns > last_evaluated_target_present_ns_ + max_drift_ns) {
            // Actual presentation stalled far past the planned slot; re-anchor to reality.
            last_target_present_ns_ = presented_monotonic_ns;
            consecutive_overheld_frames_ = 0;
        } else {
            last_target_present_ns_ = last_evaluated_target_present_ns_;
            if (last_evaluated_pulled_back_ || !last_evaluated_was_overheld_) {
                consecutive_overheld_frames_ = 0;
            } else {
                consecutive_overheld_frames_++;
            }
        }
    } else {
        last_target_present_ns_ = presented_monotonic_ns;
        consecutive_overheld_frames_ = 0;
    }

    pending_deadline_ns_ = kUnknownInt64;
    first_seen_capture_seq_ = kUnknownInt64;
    first_seen_monotonic_ns_ = kUnknownInt64;
    last_evaluated_capture_seq_ = kUnknownInt64;
    last_evaluated_target_present_ns_ = kUnknownInt64;
    last_evaluated_was_overheld_ = false;
    last_evaluated_pulled_back_ = false;
}

bool RealFramePacer::HasActiveState() const {
    return has_active_epoch_ || has_presented_ ||
           last_presented_capture_seq_ != kUnknownInt64 ||
           last_presented_source_ts_ns_ != kUnknownInt64 ||
           last_presented_acquire_ns_ != kUnknownInt64 ||
           last_presented_monotonic_ns_ != kUnknownInt64 ||
           last_target_present_ns_ != kUnknownInt64 ||
           pending_deadline_ns_ != kUnknownInt64 ||
           first_seen_capture_seq_ != kUnknownInt64 ||
           first_seen_monotonic_ns_ != kUnknownInt64 ||
           last_evaluated_capture_seq_ != kUnknownInt64 ||
           last_evaluated_target_present_ns_ != kUnknownInt64 ||
           estimated_source_period_ns_ != kUnknownInt64 ||
           source_interval_count_ > 0 || consecutive_overheld_frames_ > 0 ||
           touch_preempt_active_;
}

int64_t RealFramePacer::LastPresentedCaptureSeq() const {
    return last_presented_capture_seq_;
}

int64_t RealFramePacer::LastPresentedSourceTimestampNs() const {
    return last_presented_source_ts_ns_;
}

int64_t RealFramePacer::EstimatedSourcePeriodNs() const {
    return estimated_source_period_ns_;
}

int64_t RealFramePacer::ActiveDisplayPeriodNs() const {
    return active_display_period_ns_;
}

void RealFramePacer::ClearAllState(bool clear_display_period) {
    if (clear_display_period) {
        active_display_period_ns_ = kUnknownInt64;
    }
    has_active_epoch_ = false;
    active_epoch_ = FrameIdentity{};
    has_presented_ = false;
    last_presented_capture_seq_ = kUnknownInt64;
    last_presented_source_ts_ns_ = kUnknownInt64;
    last_presented_acquire_ns_ = kUnknownInt64;
    last_presented_monotonic_ns_ = kUnknownInt64;
    touch_preempt_active_ = false;
    ResetScheduleOnly();
    ClearSourcePeriodEstimator();
}

void RealFramePacer::ResetScheduleOnly() {
    last_target_present_ns_ = kUnknownInt64;
    pending_deadline_ns_ = kUnknownInt64;
    first_seen_capture_seq_ = kUnknownInt64;
    first_seen_monotonic_ns_ = kUnknownInt64;
    last_evaluated_capture_seq_ = kUnknownInt64;
    last_evaluated_target_present_ns_ = kUnknownInt64;
    last_evaluated_was_overheld_ = false;
    last_evaluated_pulled_back_ = false;
    consecutive_overheld_frames_ = 0;
}

void RealFramePacer::ClearSourcePeriodEstimator() {
    source_intervals_ns_.fill(0);
    source_interval_count_ = 0;
    source_interval_cursor_ = 0;
    estimated_source_period_ns_ = kUnknownInt64;
}

void RealFramePacer::RecordSourceIntervalSample(int64_t interval_ns) {
    source_intervals_ns_[source_interval_cursor_] = interval_ns;
    source_interval_cursor_ = (source_interval_cursor_ + 1) % kSourceIntervalWindow;
    if (source_interval_count_ < kSourceIntervalWindow) {
        source_interval_count_++;
    }

    const size_t count = std::min(source_interval_count_, kSourceIntervalWindow);
    std::array<int64_t, kSourceIntervalWindow> sorted{};
    for (size_t i = 0; i < count; ++i) {
        const int64_t value = source_intervals_ns_[i];
        size_t pos = i;
        while (pos > 0 && sorted[pos - 1] > value) {
            sorted[pos] = sorted[pos - 1];
            --pos;
        }
        sorted[pos] = value;
    }
    estimated_source_period_ns_ = sorted[count / 2];
}

int64_t RealFramePacer::ResolveEffectiveDisplayPeriodNs(const PacerInput &input) {
    if (HasExplicitDisplayConfig(config_)) {
        const int64_t configured_ns = ResolveConfigDisplayPeriodNs(config_);
        if (configured_ns != kUnknownInt64 && active_display_period_ns_ != kUnknownInt64 &&
            DisplayPeriodChangedSignificantly(active_display_period_ns_, configured_ns)) {
            ResetScheduleOnly();
        }
        active_display_period_ns_ = configured_ns;
        return active_display_period_ns_;
    }

    if (input.last_vsync_monotonic_ns != kUnknownInt64 &&
        input.next_vsync_monotonic_ns != kUnknownInt64 &&
        input.next_vsync_monotonic_ns > input.last_vsync_monotonic_ns) {
        const int64_t observed_ns = input.next_vsync_monotonic_ns - input.last_vsync_monotonic_ns;
        if (IsValidDisplayPeriodNs(observed_ns)) {
            if (active_display_period_ns_ != kUnknownInt64 &&
                DisplayPeriodChangedSignificantly(active_display_period_ns_, observed_ns)) {
                ResetScheduleOnly();
            }
            active_display_period_ns_ = observed_ns;
        }
    }
    return active_display_period_ns_;
}

DropReason RealFramePacer::ValidateCandidate(const PacerInput &input, bool check_history) const {
    const CandidateFrameMeta &candidate = input.candidate;
    if (!candidate.valid || candidate.id.capture_seq == kUnknownInt64) {
        return DropReason::kAcquireFailed;
    }

    const DropReason epoch_mismatch = ClassifyEpochMismatch(candidate.id, input.active_epoch);
    if (epoch_mismatch != DropReason::kNone) {
        return epoch_mismatch;
    }

    if (!check_history || !has_presented_) {
        return DropReason::kNone;
    }

    if (candidate.id.capture_seq == last_presented_capture_seq_) {
        return DropReason::kDuplicateFrameNoNewImage;
    }
    if (candidate.id.capture_seq < last_presented_capture_seq_) {
        return DropReason::kNonMonotonicTimestamp;
    }

    if (candidate.source_timestamp_ns != kUnknownInt64 &&
        last_presented_source_ts_ns_ != kUnknownInt64) {
        if (candidate.source_timestamp_ns == last_presented_source_ts_ns_) {
            return DropReason::kDuplicateFrameNoNewImage;
        }
        if (candidate.source_timestamp_ns < last_presented_source_ts_ns_) {
            return DropReason::kNonMonotonicTimestamp;
        }
    }

    return DropReason::kNone;
}

PacerDecision RealFramePacer::CommitPresentNow(PreviewMode mode,
                                               ActiveModeReason reason,
                                               int64_t capture_seq,
                                               int64_t target_present_ns,
                                               bool wake_immediately,
                                               bool was_overheld,
                                               bool pulled_back) {
    pending_deadline_ns_ = kUnknownInt64;
    last_evaluated_capture_seq_ = capture_seq;
    last_evaluated_target_present_ns_ = target_present_ns;
    last_evaluated_was_overheld_ = was_overheld;
    last_evaluated_pulled_back_ = pulled_back;

    PacerDecision decision{};
    decision.action = PacerAction::kPresentNow;
    decision.effective_mode = mode;
    decision.effective_reason = reason;
    decision.target_present_monotonic_ns = target_present_ns;
    decision.accepted_capture_seq = capture_seq;
    decision.wake_immediately = wake_immediately;
    return decision;
}

PacerDecision RealFramePacer::CommitWaitUntil(int64_t capture_seq,
                                              int64_t target_present_ns,
                                              int64_t wait_until_ns) {
    pending_deadline_ns_ = wait_until_ns;

    PacerDecision decision{};
    decision.action = PacerAction::kWaitUntilDeadline;
    decision.effective_mode = PreviewMode::kRealFramePacing;
    decision.effective_reason = ActiveModeReason::kDebugSwitchEnabled;
    decision.target_present_monotonic_ns = target_present_ns;
    decision.wait_until_monotonic_ns = wait_until_ns;
    decision.accepted_capture_seq = capture_seq;
    return decision;
}

int64_t RealFramePacer::EffectiveMaxHoldNs() const {
    return (config_.max_hold_ns > 0) ? config_.max_hold_ns : kDefaultMaxHoldNs;
}

int64_t RealFramePacer::EffectiveStreamGapResetNs() const {
    return (config_.stream_gap_reset_ns > 0) ? config_.stream_gap_reset_ns
                                             : kDefaultStreamGapResetNs;
}

int64_t RealFramePacer::EffectiveSafetyMarginNs(int64_t display_period_ns) const {
    const int64_t raw =
        (config_.safety_margin_ns >= 0) ? config_.safety_margin_ns : kDefaultSafetyMarginNs;
    const int64_t max_safe = std::max<int64_t>(0, display_period_ns / 4);
    return std::min(raw, max_safe);
}

}  // namespace petit::preview
