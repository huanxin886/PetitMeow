#ifndef PETIT_PREVIEW_PACER_H
#define PETIT_PREVIEW_PACER_H

#include "preview_contract.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace petit::preview {

// Pure C++17 real-frame pacing state machine for P1 preview smoothness.
//
// Invariants:
// - No EGL, Binder, platform, threading, or real sleep dependencies.
// - Never owns AImage or AHardwareBuffer handles; evaluates metadata only.
// - Output content timestamps and capture sequences are strictly monotonic
//   within an epoch; never requests a duplicate swap when no new frame arrived.
// - Stop, blank, surface detach/swap, epoch change, and active touch preemption
//   immediately cancel pending waits.
// - Disabling or shutting down leaves zero residual runtime state.
class RealFramePacer {
public:
    explicit RealFramePacer(PacerConfig config = {});

    void SetConfig(const PacerConfig &config);
    const PacerConfig &GetConfig() const;

    void Reset(ResetTrigger trigger, int64_t now_monotonic_ns);

    PacerDecision Evaluate(const PacerInput &input);
    void NotifyPresented(const CandidateFrameMeta &frame, int64_t presented_monotonic_ns);

    bool HasActiveState() const;
    int64_t LastPresentedCaptureSeq() const;
    int64_t LastPresentedSourceTimestampNs() const;
    int64_t EstimatedSourcePeriodNs() const;
    int64_t ActiveDisplayPeriodNs() const;

private:
    static constexpr size_t kSourceIntervalWindow = 7;

    void ClearAllState(bool clear_display_period);
    void ResetScheduleOnly();
    void ClearSourcePeriodEstimator();
    void RecordSourceIntervalSample(int64_t interval_ns);
    int64_t ResolveEffectiveDisplayPeriodNs(const PacerInput &input);
    DropReason ValidateCandidate(const PacerInput &input, bool check_history) const;
    PacerDecision CommitPresentNow(PreviewMode mode,
                                   ActiveModeReason reason,
                                   int64_t capture_seq,
                                   int64_t target_present_ns,
                                   bool wake_immediately,
                                   bool was_overheld,
                                   bool pulled_back);
    PacerDecision CommitWaitUntil(int64_t capture_seq,
                                  int64_t target_present_ns,
                                  int64_t wait_until_ns);
    int64_t EffectiveMaxHoldNs() const;
    int64_t EffectiveStreamGapResetNs() const;
    int64_t EffectiveSafetyMarginNs(int64_t display_period_ns) const;

    PacerConfig config_{};
    int64_t active_display_period_ns_ = kUnknownInt64;

    bool has_active_epoch_ = false;
    FrameIdentity active_epoch_{};

    bool has_presented_ = false;
    int64_t last_presented_capture_seq_ = kUnknownInt64;
    int64_t last_presented_source_ts_ns_ = kUnknownInt64;
    int64_t last_presented_acquire_ns_ = kUnknownInt64;
    int64_t last_presented_monotonic_ns_ = kUnknownInt64;

    int64_t last_target_present_ns_ = kUnknownInt64;
    int64_t pending_deadline_ns_ = kUnknownInt64;

    int64_t first_seen_capture_seq_ = kUnknownInt64;
    int64_t first_seen_monotonic_ns_ = kUnknownInt64;

    int64_t last_evaluated_capture_seq_ = kUnknownInt64;
    int64_t last_evaluated_target_present_ns_ = kUnknownInt64;
    bool last_evaluated_was_overheld_ = false;
    bool last_evaluated_pulled_back_ = false;
    int32_t consecutive_overheld_frames_ = 0;

    bool touch_preempt_active_ = false;

    std::array<int64_t, kSourceIntervalWindow> source_intervals_ns_{};
    size_t source_interval_count_ = 0;
    size_t source_interval_cursor_ = 0;
    int64_t estimated_source_period_ns_ = kUnknownInt64;
};

}  // namespace petit::preview

#endif  // PETIT_PREVIEW_PACER_H
