#ifndef PETIT_PREVIEW_INTERPOLATOR_H
#define PETIT_PREVIEW_INTERPOLATOR_H

#include "preview_contract.h"

#include <cstdint>

namespace petit::preview {

// Pure C++17 MEMC interpolation scheduler, quality-guard math, and budget policy (Host-testable).
// Enforces hard invariants:
// 1. Strict midpoint synthesis (t = 0.5) only; at most 1 synthetic frame per real frame pair.
// 2. Hard 60 FPS output cap (min 16.667ms between swaps).
// 3. Immediate zero-delay cancellation on touch, guard degradation, blank, detach, or new real frame.
// 4. Scene-cut, static HUD, and low-confidence pixels strictly lock to T_n (never naive alpha blend).

struct InterpolationConfig {
    double max_output_fps = 60.0;
    double high_fps_max_output_fps = 120.0;
    int64_t min_source_interval_ns = 22000000LL;         // ~45.5 FPS: skip synthesis in 60 FPS cap mode
    int64_t high_fps_min_source_interval_ns = 10000000LL; // ~100 FPS: allow 60->120 FPS in 120 FPS cap mode
    int64_t max_source_interval_ns = 100000000LL;        // 10 FPS: skip synthesis on stalled/static stream
    int64_t midpoint_lead_margin_ns = 1500000LL;         // 1.5 ms wake/render margin
    int32_t max_synthetics_per_pair_120 = 3;             // 30->120 FPS 最多每真帧对插 3 帧 (0.25/0.50/0.75)
    float scene_cut_sad_threshold = 0.22f;
    float min_confidence_threshold = 0.45f;
    float hud_static_threshold = 0.50f;
    int64_t gpu_budget_ns = 6000000LL;                   // 6.0 ms GPU budget per synthetic frame
    int32_t gpu_over_budget_limit = 5;
};

enum class InterpAction : int32_t {
    kNone = 0,
    kWaitUntilMidpoint = 1,
    kEmitSyntheticMidpoint = 2,
};

struct InterpDecision {
    InterpAction action = InterpAction::kNone;
    int64_t wait_until_monotonic_ns = kUnknownInt64;
    int64_t target_present_monotonic_ns = kUnknownInt64;
    float alpha = 0.5f;
    bool reuse_cached_flow = false;
};

struct InterpScheduleInput {
    int64_t now_monotonic_ns = kUnknownInt64;
    PreviewMode effective_mode = PreviewMode::kPassthroughOff;
    int32_t display_refresh_milli_hz = 0;
    bool has_valid_history_pair = false;
    bool queue_has_real_frame = false;
    bool touch_active = false;
    bool blank_pending = false;
    bool detach_or_stop_pending = false;
    int64_t display_generation = 0;
    uint64_t surface_epoch = 0;
    uint64_t mode_epoch = 0;
};

// Pure quality-guard helpers (also verified by Host C++17 unit tests).
bool ShouldFallbackSceneCut(float globalMeanAbsDiff, float threshold = 0.22f);
bool ShouldLockPixelToCurrent(float hudMask, float confidence, float minConfidence = 0.45f);
float SrgbToLinear(float c);
float LinearToSrgb(float l);
float BlendSrgbLinear(float srgbA, float srgbB, float t);

class InterpolationScheduler {
public:
    explicit InterpolationScheduler(const InterpolationConfig &cfg = InterpolationConfig{});

    void SetConfig(const InterpolationConfig &cfg);
    const InterpolationConfig &GetConfig() const { return cfg_; }

    void Reset();

    // Called whenever a real frame is presented and copied into the dual-history FBO pool.
    void OnRealFramePresented(int64_t presentMonotonicNs,
                              int64_t sourceTimestampNs,
                              int64_t displayGeneration,
                              uint64_t surfaceEpoch,
                              uint64_t modeEpoch);

    // Evaluates whether a midpoint (t = 0.5) synthetic frame should be scheduled or emitted now.
    InterpDecision Evaluate(const InterpScheduleInput &input) const;

    // Called immediately after a synthetic frame is swapped to enforce max-N-per-pair.
    void OnSyntheticFrameEmitted(int64_t presentMonotonicNs);

    // Aborts remaining synthetic subframes for the current pair after a render failure
    // without incrementing TotalSyntheticEmitted().
    void AbortCurrentPair();

    // Reports measured GPU render time (ns) from EXT_disjoint_timer_query; returns true if
    // budget degradation tripped.
    bool ObserveGpuTimeNs(int64_t gpuTimeNs);
    bool IsGpuBudgetExceeded() const { return gpu_budget_tripped_; }
    void ClearGpuBudgetTrip();

    int64_t EstimatedSourceIntervalNs() const { return estimated_interval_ns_; }
    bool SyntheticEmittedForPair() const { return synthetics_emitted_for_pair_ > 0; }
    int32_t SyntheticsEmittedForPair() const { return synthetics_emitted_for_pair_; }
    uint64_t TotalSyntheticEmitted() const { return total_synthetic_emitted_; }

private:
    InterpolationConfig cfg_{};
    bool has_prev_real_ = false;
    bool has_curr_real_ = false;
    int64_t prev_real_present_ns_ = kUnknownInt64;
    int64_t curr_real_present_ns_ = kUnknownInt64;
    int64_t prev_source_ts_ns_ = kUnknownInt64;
    int64_t curr_source_ts_ns_ = kUnknownInt64;
    int64_t estimated_interval_ns_ = kUnknownInt64;
    int64_t display_generation_ = 0;
    uint64_t surface_epoch_ = 0;
    uint64_t mode_epoch_ = 0;
    int32_t synthetics_emitted_for_pair_ = 0;
    uint64_t total_synthetic_emitted_ = 0;
    int32_t consecutive_over_budget_ = 0;
    bool gpu_budget_tripped_ = false;
};

}  // namespace petit::preview

#endif  // PETIT_PREVIEW_INTERPOLATOR_H
