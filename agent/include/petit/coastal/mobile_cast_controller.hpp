#pragma once

#include <optional>
#include <string_view>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/types.hpp"
#include "petit/water_vision.hpp"

namespace petit::coastal {

// ---- 1. Reachability, Candidate Matching & Competitor Guard ----

inline constexpr double kCoastalFishMaxY720 = 535.0;
inline constexpr Point kDefaultPlayerFeet720{640, 420};

bool is_reachable_coastal_fish_720(const FishShadow& fish_720,
                                   double min_y_720 = 115.0,
                                   double max_y_720 = kCoastalFishMaxY720,
                                   double max_dist_720 = 535.0,
                                   Point player_720 = kDefaultPlayerFeet720) noexcept;

std::optional<FishShadow> match_fish_shadow_720(const std::vector<FishShadow>& candidates_720,
                                                Point ref_xy_720,
                                                double max_distance_720,
                                                bool expect_gold,
                                                std::string_view target_quality = "all");

bool is_fish_contested_by_competitor(const FishShadow& target_fish_720,
                                     const std::vector<CompetitorHit>& competitors_720,
                                     double guard_radius_720 = 110.0) noexcept;

// ---- 2. Two-Angle Specular-Glare Fish Verifier (MaaPetit main@a326d64 _verify_fish_multi_angle) ----

enum class FishVerifyActionKind {
    WaitAndCaptureSettle,
    YawTowardOceanAndCapture,
    WaitAndRetryShiftedCapture,
    ConfirmedReadyToCast,
    RestoreYawAndReject,
    RejectedNoYaw,
};

struct FishVerifyAction {
    FishVerifyActionKind kind = FishVerifyActionKind::RejectedNoYaw;
    int camera_yaw_dx_720 = 0;
    double wait_s = 0.0;
    std::optional<FishShadow> verified_fish_720;
    int net_applied_yaw_dx_720 = 0;
};

class MultiAngleFishVerifier {
public:
    MultiAngleFishVerifier(OceanSide ocean_side,
                           FishShadow initial_candidate_720,
                           std::string_view target_quality = "all");

    FishVerifyAction start();
    FishVerifyAction on_detections_720(const std::vector<FishShadow>& detected_720);

    int applied_yaw_dx_720() const noexcept { return applied_yaw_dx_; }

private:
    enum class Stage {
        Idle,
        WaitSettle,
        ShiftedAttempt1,
        ShiftedAttempt2,
        Done,
    };

    OceanSide ocean_side_ = OceanSide::Right;
    FishShadow candidate_720_{};
    FishShadow settled_720_{};
    std::string target_quality_ = "all";
    Stage stage_ = Stage::Idle;
    int applied_yaw_dx_ = 0;
};

// ---- 3. Bite-Wait Early Escape Monitor (MaaPetit main@a326d64 _check_coastal_escape) ----

class CoastalBiteEscapeMonitor {
public:
    explicit CoastalBiteEscapeMonitor(Point drop_xy_720,
                                      double grace_period_s = 7.5,
                                      double check_interval_s = 0.45,
                                      double nearby_radius_720 = 185.0,
                                      int required_empty_streak = 3) noexcept;

    void reset() noexcept;
    bool should_sample(double now_s, double bite_wait_start_s) const noexcept;
    // Returns true when no fish shadow remains within 185px of bobber drop for 3 consecutive checks.
    bool record_sample(double now_s,
                       double bite_wait_start_s,
                       const std::vector<FishShadow>& detected_720) noexcept;

    int empty_streak() const noexcept { return empty_streak_; }

private:
    Point drop_xy_720_{};
    double grace_s_ = 7.5;
    double interval_s_ = 0.45;
    double radius_720_ = 185.0;
    int required_streak_ = 3;
    int empty_streak_ = 0;
    std::optional<double> last_check_s_;
};

// ---- 4. Mobile Closed-Loop Yaw-Align + Charge-Hold Cast Controller ----
// Adapts PC mouse reticle dragging to mobile touch mechanics:
//   Step A: Yaw camera horizontally so the player's forward cast plane passes through target fish.
//   Step B: Press & hold cast button for distance-calibrated duration while monitoring ReticleClassifierAI:
//           - Solid/Hit white ring -> release immediately to cast onto fish.
//           - Red land ring        -> slide finger to cancel button so cast never bounces off land.

struct MobileCastConfig {
    double center_x_720 = 640.0;
    double player_y_720 = 420.0;
    double align_deadband_px_720 = 16.0;
    double yaw_gain_dx_per_px = 0.52;
    int max_align_step_dx_720 = 185;
    int max_align_attempts = 4;

    double min_cast_dist_720 = 110.0;
    double max_cast_dist_720 = 515.0;
    int min_charge_hold_ms = 60;
    int max_charge_hold_ms = 1360;
    int red_abort_warmup_ms = 120;
    int solid_search_overtime_ms = 220;
    bool require_solid_hit = false;
};

enum class ChargeCastDecisionKind {
    YawCameraToAlign,
    KeepHoldingCast,
    ReleaseToCast,
    SlideToCancel,
};

struct ChargeCastDecision {
    ChargeCastDecisionKind kind = ChargeCastDecisionKind::SlideToCancel;
    int camera_yaw_dx_720 = 0;
    int planned_hold_ms = 0;
};

class MobileChargeCastController {
public:
    explicit MobileChargeCastController(MobileCastConfig cfg = {}) noexcept;

    const MobileCastConfig& config() const noexcept { return cfg_; }

    int compute_align_yaw_dx(const FishShadow& target_fish_720) const noexcept;
    int estimate_charge_hold_ms(const FishShadow& target_fish_720) const noexcept;

    // Evaluates pre-cast horizontal alignment; returns YawCameraToAlign until fish lies inside deadband,
    // or KeepHoldingCast (with planned_hold_ms populated) once aligned to begin pressing the cast button.
    ChargeCastDecision plan_alignment_or_start_charge(const FishShadow& target_fish_720,
                                                      int align_attempt) const noexcept;

    // Evaluates live reticle feedback during mobile cast button press-and-hold.
    ChargeCastDecision evaluate_live_charge(int elapsed_hold_ms,
                                            int planned_hold_ms,
                                            BobberState cv_bobber_state,
                                            std::optional<ReticleClassification> ai_reticle = std::nullopt,
                                            bool competitor_intruded = false) const noexcept;

private:
    MobileCastConfig cfg_{};
};

} // namespace petit::coastal
