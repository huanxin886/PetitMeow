#include "petit/coastal/mobile_cast_controller.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace petit::coastal {

bool is_reachable_coastal_fish_720(const FishShadow& fish_720,
                                   double min_y_720,
                                   double max_y_720,
                                   double max_dist_720,
                                   Point player_720) noexcept {
    if (static_cast<double>(fish_720.cy) < min_y_720 ||
        static_cast<double>(fish_720.cy) > max_y_720) {
        return false;
    }
    const double dist = std::hypot(static_cast<double>(fish_720.cx - player_720.x),
                                   static_cast<double>(fish_720.cy - player_720.y));
    return dist <= max_dist_720;
}

std::optional<FishShadow> match_fish_shadow_720(const std::vector<FishShadow>& candidates_720,
                                                Point ref_xy_720,
                                                double max_distance_720,
                                                bool expect_gold,
                                                std::string_view target_quality) {
    std::optional<FishShadow> best;
    double best_dist = std::numeric_limits<double>::infinity();

    for (const FishShadow& cand : candidates_720) {
        if (!matches_target_quality(cand, target_quality)) {
            continue;
        }
        if (expect_gold && !cand.is_gold) {
            continue;
        }
        const double d = std::hypot(static_cast<double>(cand.cx - ref_xy_720.x),
                                    static_cast<double>(cand.cy - ref_xy_720.y));
        if (d <= max_distance_720 && d < best_dist) {
            best_dist = d;
            best = cand;
        }
    }
    return best;
}

bool is_fish_contested_by_competitor(const FishShadow& target_fish_720,
                                     const std::vector<CompetitorHit>& competitors_720,
                                     double guard_radius_720) noexcept {
    for (const CompetitorHit& comp : competitors_720) {
        if (!comp.detected) {
            continue;
        }
        const double d = std::hypot(static_cast<double>(target_fish_720.cx - comp.center.x),
                                    static_cast<double>(target_fish_720.cy - comp.center.y));
        if (d <= guard_radius_720) {
            return true;
        }
    }
    return false;
}

MultiAngleFishVerifier::MultiAngleFishVerifier(OceanSide ocean_side,
                                               FishShadow initial_candidate_720,
                                               std::string_view target_quality)
    : ocean_side_(ocean_side),
      candidate_720_(std::move(initial_candidate_720)),
      target_quality_(target_quality) {}

FishVerifyAction MultiAngleFishVerifier::start() {
    if (ocean_side_ == OceanSide::None) {
        stage_ = Stage::Done;
        return FishVerifyAction{};
    }
    stage_ = Stage::WaitSettle;
    applied_yaw_dx_ = 0;
    FishVerifyAction act{};
    act.kind = FishVerifyActionKind::WaitAndCaptureSettle;
    act.wait_s = 0.15;
    return act;
}

FishVerifyAction MultiAngleFishVerifier::on_detections_720(
    const std::vector<FishShadow>& detected_720) {
    if (stage_ == Stage::WaitSettle) {
        std::vector<FishShadow> filtered;
        filtered.reserve(detected_720.size());
        for (const FishShadow& f : detected_720) {
            if (is_reachable_coastal_fish_720(f, 125.0, kCoastalFishMaxY720, 520.0)) {
                filtered.push_back(f);
            }
        }
        const auto settled = match_fish_shadow_720(
            filtered, {candidate_720_.cx, candidate_720_.cy}, 95.0, candidate_720_.is_gold, target_quality_);
        if (!settled.has_value()) {
            stage_ = Stage::Done;
            return FishVerifyAction{};
        }
        settled_720_ = *settled;
        applied_yaw_dx_ = (ocean_side_ == OceanSide::Left) ? -65 : 65;
        stage_ = Stage::ShiftedAttempt1;

        FishVerifyAction act{};
        act.kind = FishVerifyActionKind::YawTowardOceanAndCapture;
        act.camera_yaw_dx_720 = applied_yaw_dx_;
        act.wait_s = 0.12;
        act.net_applied_yaw_dx_720 = applied_yaw_dx_;
        return act;
    }

    if (stage_ == Stage::ShiftedAttempt1 || stage_ == Stage::ShiftedAttempt2) {
        std::vector<FishShadow> reachable;
        reachable.reserve(detected_720.size());
        for (const FishShadow& f : detected_720) {
            if (is_reachable_coastal_fish_720(f)) {
                reachable.push_back(f);
            }
        }
        const auto verified = match_fish_shadow_720(
            reachable, {settled_720_.cx, settled_720_.cy}, 150.0, settled_720_.is_gold, target_quality_);
        if (verified.has_value()) {
            stage_ = Stage::Done;
            FishVerifyAction act{};
            act.kind = FishVerifyActionKind::ConfirmedReadyToCast;
            act.verified_fish_720 = *verified;
            act.net_applied_yaw_dx_720 = applied_yaw_dx_;
            return act;
        }
        if (stage_ == Stage::ShiftedAttempt1) {
            // Allow one brief re-capture in case breaking surf momentarily occluded the silhouette.
            stage_ = Stage::ShiftedAttempt2;
            FishVerifyAction act{};
            act.kind = FishVerifyActionKind::WaitAndRetryShiftedCapture;
            act.wait_s = 0.10;
            act.net_applied_yaw_dx_720 = applied_yaw_dx_;
            return act;
        }

        stage_ = Stage::Done;
        const int restore_dx = -applied_yaw_dx_;
        applied_yaw_dx_ = 0;
        FishVerifyAction act{};
        act.kind = FishVerifyActionKind::RestoreYawAndReject;
        act.camera_yaw_dx_720 = restore_dx;
        act.wait_s = 0.08;
        act.net_applied_yaw_dx_720 = 0;
        return act;
    }

    return FishVerifyAction{};
}

CoastalBiteEscapeMonitor::CoastalBiteEscapeMonitor(Point drop_xy_720,
                                                   double grace_period_s,
                                                   double check_interval_s,
                                                   double nearby_radius_720,
                                                   int required_empty_streak) noexcept
    : drop_xy_720_(drop_xy_720),
      grace_s_(std::max(0.0, grace_period_s)),
      interval_s_(std::max(0.05, check_interval_s)),
      radius_720_(std::max(10.0, nearby_radius_720)),
      required_streak_(std::max(1, required_empty_streak)) {}

void CoastalBiteEscapeMonitor::reset() noexcept {
    empty_streak_ = 0;
    last_check_s_.reset();
}

bool CoastalBiteEscapeMonitor::should_sample(double now_s, double bite_wait_start_s) const noexcept {
    if ((now_s - bite_wait_start_s) < grace_s_) {
        return false;
    }
    if (last_check_s_.has_value() && (now_s - *last_check_s_) < interval_s_) {
        return false;
    }
    return true;
}

bool CoastalBiteEscapeMonitor::record_sample(double now_s,
                                             double bite_wait_start_s,
                                             const std::vector<FishShadow>& detected_720) noexcept {
    if (!should_sample(now_s, bite_wait_start_s)) {
        return false;
    }
    last_check_s_ = now_s;
    for (const FishShadow& f : detected_720) {
        const double d = std::hypot(static_cast<double>(f.cx - drop_xy_720_.x),
                                    static_cast<double>(f.cy - drop_xy_720_.y));
        if (d <= radius_720_) {
            empty_streak_ = 0;
            return false;
        }
    }
    ++empty_streak_;
    return empty_streak_ >= required_streak_;
}

MobileChargeCastController::MobileChargeCastController(MobileCastConfig cfg) noexcept : cfg_(cfg) {}

int MobileChargeCastController::compute_align_yaw_dx(const FishShadow& target_fish_720) const noexcept {
    const double err_x = static_cast<double>(target_fish_720.cx) - cfg_.center_x_720;
    if (std::abs(err_x) <= cfg_.align_deadband_px_720) {
        return 0;
    }
    int raw_dx = static_cast<int>(std::lround(err_x * cfg_.yaw_gain_dx_per_px));
    if (raw_dx == 0) {
        raw_dx = (err_x > 0.0) ? 1 : -1;
    }
    return std::clamp(raw_dx, -cfg_.max_align_step_dx_720, cfg_.max_align_step_dx_720);
}

int MobileChargeCastController::estimate_charge_hold_ms(const FishShadow& target_fish_720) const noexcept {
    const double dist = std::hypot(static_cast<double>(target_fish_720.cx) - cfg_.center_x_720,
                                   static_cast<double>(target_fish_720.cy) - cfg_.player_y_720);
    const double span = std::max(1.0, cfg_.max_cast_dist_720 - cfg_.min_cast_dist_720);
    const double t = std::clamp((dist - cfg_.min_cast_dist_720) / span, 0.0, 1.0);
    const double hold = static_cast<double>(cfg_.min_charge_hold_ms) +
                        t * static_cast<double>(cfg_.max_charge_hold_ms - cfg_.min_charge_hold_ms);
    return std::clamp(static_cast<int>(std::lround(hold)),
                      cfg_.min_charge_hold_ms,
                      cfg_.max_charge_hold_ms);
}

ChargeCastDecision MobileChargeCastController::plan_alignment_or_start_charge(
    const FishShadow& target_fish_720,
    int align_attempt) const noexcept {
    const double err_x = std::abs(static_cast<double>(target_fish_720.cx) - cfg_.center_x_720);
    if (align_attempt < cfg_.max_align_attempts) {
        const int yaw_dx = compute_align_yaw_dx(target_fish_720);
        if (yaw_dx != 0) {
            return {ChargeCastDecisionKind::YawCameraToAlign, yaw_dx, 0};
        }
    } else if (err_x > cfg_.align_deadband_px_720 * 2.2) {
        return {ChargeCastDecisionKind::SlideToCancel, 0, 0};
    }

    return {ChargeCastDecisionKind::KeepHoldingCast, 0, estimate_charge_hold_ms(target_fish_720)};
}

ChargeCastDecision MobileChargeCastController::evaluate_live_charge(
    int elapsed_hold_ms,
    int planned_hold_ms,
    BobberState cv_bobber_state,
    std::optional<ReticleClassification> ai_reticle,
    bool competitor_intruded) const noexcept {
    if (competitor_intruded) {
        return {ChargeCastDecisionKind::SlideToCancel, 0, planned_hold_ms};
    }

    BobberState fused_state = cv_bobber_state;
    if (ai_reticle.has_value() && ai_reticle->confidence >= 0.55) {
        switch (ai_reticle->label) {
        case ReticleClass::Solid:
            fused_state = BobberState::Hit;
            break;
        case ReticleClass::Red:
            fused_state = BobberState::Red;
            break;
        case ReticleClass::Miss:
            if (fused_state == BobberState::None) {
                fused_state = BobberState::Miss;
            }
            break;
        case ReticleClass::None:
        default:
            break;
        }
    }

    if (fused_state == BobberState::Hit) {
        return {ChargeCastDecisionKind::ReleaseToCast, 0, planned_hold_ms};
    }
    if (fused_state == BobberState::Red && elapsed_hold_ms >= cfg_.red_abort_warmup_ms) {
        return {ChargeCastDecisionKind::SlideToCancel, 0, planned_hold_ms};
    }

    if (elapsed_hold_ms >= planned_hold_ms) {
        if (!cfg_.require_solid_hit && fused_state != BobberState::Red) {
            return {ChargeCastDecisionKind::ReleaseToCast, 0, planned_hold_ms};
        }
        if (elapsed_hold_ms >= planned_hold_ms + cfg_.solid_search_overtime_ms) {
            return {ChargeCastDecisionKind::SlideToCancel, 0, planned_hold_ms};
        }
    }
    return {ChargeCastDecisionKind::KeepHoldingCast, 0, planned_hold_ms};
}

} // namespace petit::coastal
