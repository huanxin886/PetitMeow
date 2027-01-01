#include "petit/line_route.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <vector>

#include "petit/common/math/stats.hpp"
#include "petit/common/vision/color.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/nav/camera_control.hpp"
#include "petit/task_recovery.hpp"

namespace petit {
namespace {

constexpr double kPi = std::numbers::pi;

int min_yaw_dx(std::optional<double> ppd) noexcept {
    if (!ppd.has_value()) {
        return 12;
    }
    return std::clamp(static_cast<int>(std::lround(1.0 * (*ppd))), 6, 16);
}

bool perform_yaw_drag(TaskContext& ctx,
                      VirtualJoystick& joy,
                      int dx,
                      const YawDragFn& drag_fn) {
    if (dx == 0) {
        return true;
    }
    if (drag_fn) {
        return drag_fn(dx);
    }
    nav::SegmentedYawConfig cfg{};
    cfg.max_seg_px = 260.0;
    cfg.min_rem_px = 0.5;
    cfg.steps = 6;
    cfg.step_dt_s = 0.018;
    cfg.inter_seg_wait_s = 0.055;
    cfg.release_before = true;
    cfg.release_reason = TouchReleaseReason::SharpTurn;
    cfg.stop_on_drag_fail = true;
    const auto res = nav::drag_yaw_segmented(
        joy,
        static_cast<double>(dx),
        cfg,
        [&]() { return ctx.should_stop(); },
        [&](double s) {
            if (ctx.clock) {
                ctx.clock->sleep_s(s);
            }
        });
    return res.completed;
}

void sleep_yaw_settle(TaskContext& ctx, double seconds) {
    if (!ctx.clock || seconds <= 0.0) {
        return;
    }
    double rem = seconds;
    while (rem > 1e-6 && !ctx.should_stop()) {
        const double step = std::min(rem, 0.05);
        ctx.clock->sleep_s(step);
        rem -= step;
    }
}

double default_ppd_from_joy(const VirtualJoystick& joy) noexcept {
    const double deg_per_px = joy.effective_deg_per_camera_px720();
    if (std::isfinite(deg_per_px) && deg_per_px > 1e-4) {
        const double ppd = 1.0 / deg_per_px;
        if (ppd >= kYawMinPxPerDeg && ppd <= kYawMaxPxPerDeg) {
            return ppd;
        }
    }
    return kYawDefaultPxPerDeg;
}

double median_slope_with_zero_prior(const std::vector<double>& slopes) {
    if (slopes.empty()) {
        return 0.0;
    }
    std::vector<double> values = slopes;
    values.push_back(0.0);
    return common::median_small(values);
}

} // namespace

std::optional<double> corner_leg_slope(CornerPoint near_xy,
                                       CornerPoint far_xy,
                                       CornerPoint player_xy,
                                       double min_run_px,
                                       double max_slope) noexcept {
    const double run = far_xy.x - near_xy.x;
    if (std::abs(run) < min_run_px || (near_xy.x - player_xy.x) * run < 0.0) {
        return std::nullopt;
    }
    const double slope = (far_xy.y - near_xy.y) / run;
    if (!std::isfinite(slope) || std::abs(slope) > max_slope) {
        return std::nullopt;
    }
    return slope;
}

std::optional<double> corner_ahead_px(CornerPoint near_xy,
                                      CornerPoint far_xy,
                                      CornerPoint player_xy,
                                      std::optional<double> leg_slope_override,
                                      double min_run_px,
                                      double max_slope) noexcept {
    const auto raw_slope = corner_leg_slope(near_xy, far_xy, player_xy, min_run_px, max_slope);
    if (!raw_slope.has_value()) {
        return std::nullopt;
    }
    const double use_slope = leg_slope_override.value_or(*raw_slope);
    return player_xy.y - (near_xy.y + (player_xy.x - near_xy.x) * use_slope);
}

std::optional<double> white_line_corner_leg_slope(const LineObservation& obs,
                                                  std::optional<Point> player_xy,
                                                  double min_run_px,
                                                  double max_slope) {
    if (obs.status != RouteStatus::Follow || !obs.target_xy.has_value() || !obs.preview_xy.has_value()) {
        return std::nullopt;
    }
    const Point feet_pt = player_xy.value_or(obs.feet);
    return corner_leg_slope(
        {static_cast<double>(obs.target_xy->x), static_cast<double>(obs.target_xy->y)},
        {static_cast<double>(obs.preview_xy->x), static_cast<double>(obs.preview_xy->y)},
        {static_cast<double>(feet_pt.x), static_cast<double>(feet_pt.y)},
        min_run_px,
        max_slope);
}

std::optional<double> white_line_corner_ahead_px(const LineObservation& obs,
                                                 std::optional<Point> player_xy,
                                                 std::optional<double> leg_slope,
                                                 double min_run_px,
                                                 double max_slope) {
    if (obs.status != RouteStatus::Follow || !obs.target_xy.has_value() || !obs.preview_xy.has_value()) {
        return std::nullopt;
    }
    const Point feet_pt = player_xy.value_or(obs.feet);
    return corner_ahead_px(
        {static_cast<double>(obs.target_xy->x), static_cast<double>(obs.target_xy->y)},
        {static_cast<double>(obs.preview_xy->x), static_cast<double>(obs.preview_xy->y)},
        {static_cast<double>(feet_pt.x), static_cast<double>(feet_pt.y)},
        leg_slope,
        min_run_px,
        max_slope);
}

void CornerApproachGuard::reset() noexcept {
    corner_slopes.clear();
    corner_steps = 0;
    corner_stalls = 0;
    corner_skip = false;
    at_corner = false;
    back_steps = 0;
    last_tap_ahead_px.reset();
    last_tap_held_s = 0.0;
    last_tap_at_s.reset();
    last_tap_after_pause = false;
}

void CornerApproachGuard::reset_on_lost_or_dead_end() noexcept {
    last_tap_ahead_px.reset();
    last_tap_held_s = 0.0;
    last_tap_at_s.reset();
    last_tap_after_pause = false;
    corner_slopes.clear();
    at_corner = false;
    back_steps = 0;
}

void CornerApproachGuard::reset_after_pause() noexcept {
    last_tap_ahead_px.reset();
    last_tap_held_s = 0.0;
    last_tap_at_s.reset();
    last_tap_after_pause = false;
    corner_slopes.clear();
}

void CornerApproachGuard::update_pause_edge(double now_s) noexcept {
    const bool prev_after_pause = after_pause;
    const double gap_s =
        last_step_at_s.has_value() ? (now_s - *last_step_at_s - last_step_cost_s) : 0.0;
    after_pause = last_step_at_s.has_value() && (gap_s > kCornerPauseS);
    pause_reset_corner = after_pause && !prev_after_pause;
    last_step_at_s = now_s;
    last_step_cost_s = 0.0;
}

void CornerApproachGuard::learn_bidirectional_tap(double moved_px_720,
                                                  double held_s,
                                                  bool learn_min_tap) noexcept {
    if (!std::isfinite(moved_px_720) || !std::isfinite(held_s) || held_s <= 1e-4) {
        return;
    }
    const double sample =
        std::clamp(moved_px_720 / held_s, kCornerTapPxPerSMin720, kCornerTapPxPerSMax720);
    bidir_tap_px_per_s_720 = 0.5 * (bidir_tap_px_per_s_720 + sample);
    if (held_s <= kCornerTapMinS + 1e-6) {
        if (learn_min_tap) {
            const double step_sample = std::clamp(moved_px_720, 0.0, kCornerMinTapMaxPx720);
            min_tap_px_720 = min_tap_px_720.has_value()
                                 ? (0.5 * (*min_tap_px_720 + step_sample))
                                 : step_sample;
        }
    } else if (min_tap_px_720.has_value() && moved_px_720 < *min_tap_px_720) {
        min_tap_px_720 = 0.5 * (*min_tap_px_720 + std::max(0.0, moved_px_720));
    }
}

double CornerApproachGuard::estimate_bidirectional_tap_px_720(double held_s) const noexcept {
    if (held_s <= kCornerTapMinS + 1e-6 && min_tap_px_720.has_value()) {
        return *min_tap_px_720;
    }
    const double linear_px = held_s * bidir_tap_px_per_s_720 + kCornerTapGlidePx720;
    if (min_tap_px_720.has_value()) {
        return std::max(linear_px, *min_tap_px_720);
    }
    return linear_px;
}

void CornerApproachGuard::observe_slope(std::optional<double> slope) {
    if (!slope.has_value()) {
        return;
    }
    if (corner_slopes.size() >= kMaxSlopeHistory) {
        corner_slopes.erase(corner_slopes.begin());
    }
    corner_slopes.push_back(*slope);
}

double CornerApproachGuard::effective_slope() const {
    return median_slope_with_zero_prior(corner_slopes);
}

bool CornerApproachGuard::record_tap_progress(double prev_ahead_px,
                                              double cur_ahead_px,
                                              double min_progress_px,
                                              int stall_taps_limit,
                                              int max_steps) noexcept {
    ++corner_steps;
    const double moved = prev_ahead_px - cur_ahead_px;
    if (moved < min_progress_px) {
        ++corner_stalls;
        if (corner_stalls >= stall_taps_limit) {
            corner_skip = true;
        }
    } else {
        corner_stalls = 0;
    }
    if (corner_steps >= max_steps) {
        corner_skip = true;
    }
    return !corner_skip;
}

std::optional<double> CornerApproachGuard::evaluate_step(const LineObservation& obs,
                                                         bool align_camera,
                                                         bool pivoting,
                                                         bool after_pause,
                                                         double scale,
                                                         double held_s) {
    const auto prev_tap_ahead = last_tap_ahead_px;
    const double prev_tap_held = last_tap_held_s;
    last_tap_ahead_px.reset();
    last_tap_held_s = 0.0;
    at_corner = false;

    const double safe_scale = std::max(0.25, scale);
    const std::optional<double> slope =
        (align_camera && !pivoting)
            ? white_line_corner_leg_slope(obs, std::nullopt, 36.0 * safe_scale)
            : std::nullopt;

    // 沙地/花丛在单帧会将远端前瞻点拉偏 10-15px；利用直行逼近期间视角不变的特性，
    // 累帧收集斜率并额外计入一次水平先验 0.0 取中值，避免单帧歪斜导致过早转向或冲过拐点。
    std::vector<double> slopes = after_pause ? std::vector<double>{} : corner_slopes;
    if (slope.has_value()) {
        if (slopes.size() >= kMaxSlopeHistory) {
            slopes.erase(slopes.begin());
        }
        slopes.push_back(*slope);
    }
    corner_slopes.clear();

    std::optional<double> ahead;
    if (slope.has_value()) {
        const double med_slope = median_slope_with_zero_prior(slopes);
        ahead = white_line_corner_ahead_px(obs, std::nullopt, med_slope, 36.0 * safe_scale);
    }

    if (!ahead.has_value()) {
        corner_steps = 0;
        corner_stalls = 0;
        corner_skip = false;
        return std::nullopt;
    }

    if (prev_tap_ahead.has_value() && !after_pause && prev_tap_held > 1e-4) {
        const double moved = *prev_tap_ahead - *ahead;
        if (moved < kMinProgressPx720 * safe_scale) {
            // 对齐上游 #758：单次点按未前进不直接判定受阻，连续 2 次无进展再交回常规转向。
            ++corner_stalls;
            if (corner_stalls >= kStallTapsLimit) {
                corner_skip = true;
            }
        } else {
            corner_stalls = 0;
            const double sample =
                std::clamp(moved / prev_tap_held, kMinTapPxPerS * safe_scale, kMaxTapPxPerS * safe_scale);
            tap_px_per_s = 0.5 * (tap_px_per_s + sample);
        }
    }

    if (corner_skip || *ahead > kMaxAheadPx720 * safe_scale) {
        return std::nullopt;
    }
    if (*ahead <= kAtCornerThresholdPx720 * safe_scale) {
        at_corner = true;
        return std::nullopt;
    }
    ++corner_steps;
    if (corner_steps > kMaxSteps) {
        corner_skip = true;
        return std::nullopt;
    }

    corner_slopes = std::move(slopes);
    last_tap_ahead_px = *ahead;
    last_tap_held_s = std::max(0.05, held_s);
    return *ahead;
}

CornerStepDecision CornerApproachGuard::plan_bidirectional_step(const LineObservation& obs,
                                                                bool align_camera,
                                                                bool pivoting,
                                                                bool walking,
                                                                double now_s,
                                                                double scale,
                                                                double settle_s) {
    CornerStepDecision dec{};
    const auto prev_tap_ahead = last_tap_ahead_px;
    const double prev_tap_held = last_tap_held_s;
    const auto prev_tap_at = last_tap_at_s;
    const bool prev_tap_after_pause = last_tap_after_pause;
    last_tap_ahead_px.reset();
    last_tap_held_s = 0.0;
    last_tap_at_s.reset();
    last_tap_after_pause = false;
    at_corner = false;

    if (pause_reset_corner) {
        // 仅在暂停上升沿清空停顿前残留的跳过/步数/停滞/后退计数，避免慢拍（>1s）重置防振荡上限。
        corner_steps = 0;
        corner_stalls = 0;
        corner_skip = false;
        back_steps = 0;
        pause_reset_corner = false;
    }

    const double safe_scale = std::max(0.25, scale);
    const std::optional<double> slope =
        (align_camera && !pivoting)
            ? white_line_corner_leg_slope(obs, std::nullopt, 36.0 * safe_scale)
            : std::nullopt;

    std::vector<double> slopes = after_pause ? std::vector<double>{} : corner_slopes;
    if (slope.has_value()) {
        if (slopes.size() >= kMaxSlopeHistory) {
            slopes.erase(slopes.begin());
        }
        slopes.push_back(*slope);
    }
    corner_slopes.clear();

    const double med_slope = median_slope_with_zero_prior(slopes);
    std::optional<double> ahead_opt;
    if (slope.has_value()) {
        ahead_opt = white_line_corner_ahead_px(obs, std::nullopt, med_slope, 36.0 * safe_scale);
    }

    auto emit_backward_tap = [&](double overshoot_px_720) -> CornerStepDecision {
        CornerStepDecision out{};
        corner_slopes = std::move(slopes);
        bank_rejoin = true;
        if (walking) {
            last_step_cost_s = settle_s;
            out.action = CornerStepDecision::Action::StopAndSettle;
            out.est_px = 30.0 * safe_scale;
            return out;
        }
        const double est_px_720 = std::max(0.0, overshoot_px_720);
        double held_s = 0.0;
        double backed_px_720 = 0.0;
        if (back_steps == 0) {
            held_s = std::clamp(
                kCornerBackTurnS + est_px_720 / bidir_tap_px_per_s_720,
                kCornerBackMinS,
                kCornerBackMaxS);
            backed_px_720 = std::max(0.0, held_s - kCornerBackTurnS) * bidir_tap_px_per_s_720;
        } else {
            held_s = std::clamp(
                (est_px_720 - kCornerTapGlidePx720) / bidir_tap_px_per_s_720,
                kCornerTapMinS,
                kCornerBackMaxS);
            backed_px_720 = held_s * bidir_tap_px_per_s_720 + kCornerTapGlidePx720;
        }
        ++back_steps;
        last_step_cost_s = held_s + settle_s;
        out.action = CornerStepDecision::Action::BackwardTap;
        out.held_s = held_s;
        out.est_px = -backed_px_720 * safe_scale;
        return out;
    };

    if (!ahead_opt.has_value()) {
        const bool fresh_tap =
            prev_tap_ahead.has_value() && prev_tap_at.has_value() &&
            ((now_s - *prev_tap_at) <= kCornerTapFreshS);
        const double bearing_deg =
            std::abs(common::wrap_rad_pi(obs.angle - (-common::kPi * 0.5)) * (180.0 / common::kPi));
        const bool same_target_preview =
            obs.target_xy.has_value() && obs.preview_xy.has_value() &&
            obs.target_xy->x == obs.preview_xy->x && obs.target_xy->y == obs.preview_xy->y;
        const bool overshot_side_arm =
            align_camera && !pivoting &&
            obs.status == RouteStatus::Follow &&
            bearing_deg >= kCornerSideArmMinBearingDeg &&
            same_target_preview &&
            obs.target_xy->y >= obs.feet.y &&
            (fresh_tap || back_steps > 0);
        if (overshot_side_arm && back_steps < kCornerMaxBackSteps) {
            if (fresh_tap && !prev_tap_after_pause && prev_tap_held > 1e-4) {
                const double est_moved_720 =
                    std::max(0.0, *prev_tap_ahead / safe_scale) + kCornerOvershootSideArmBackPx720;
                learn_bidirectional_tap(est_moved_720, prev_tap_held, /*learn_min_tap=*/false);
            }
            return emit_backward_tap(kCornerOvershootSideArmBackPx720);
        }
        corner_steps = 0;
        corner_stalls = 0;
        corner_skip = false;
        back_steps = 0;
        return dec;
    }

    const double ahead_px = *ahead_opt;
    const double ahead_720 = ahead_px / safe_scale;
    dec.ahead_px = ahead_px;

    if (prev_tap_ahead.has_value() && prev_tap_at.has_value() &&
        !after_pause && !prev_tap_after_pause &&
        (now_s - *prev_tap_at) <= kCornerTapFreshS && prev_tap_held > 1e-4) {
        const double moved_720 = (*prev_tap_ahead - ahead_px) / safe_scale;
        if (moved_720 < kMinProgressPx720) {
            if (++corner_stalls >= kStallTapsLimit) {
                corner_skip = true;
            }
        } else {
            corner_stalls = 0;
            learn_bidirectional_tap(moved_720, prev_tap_held, /*learn_min_tap=*/true);
        }
    }

    if (corner_skip || ahead_720 > kMaxAheadPx720) {
        back_steps = 0;
        return dec;
    }

    if (walking) {
        corner_slopes = std::move(slopes);
        last_step_cost_s = settle_s;
        dec.action = CornerStepDecision::Action::StopAndSettle;
        dec.est_px = 30.0 * safe_scale;
        return dec;
    }

    if (ahead_720 < -kCornerOvershootBackPx720) {
        if (back_steps < kCornerMaxBackSteps) {
            auto back_dec = emit_backward_tap(-ahead_720);
            back_dec.ahead_px = ahead_px;
            return back_dec;
        }
        bank_rejoin = true;
        at_corner = true;
        dec.action = CornerStepDecision::Action::PivotAtCorner;
        return dec;
    }

    if (back_steps > 0 || ahead_720 <= kCornerArrivedPx720) {
        at_corner = true;
        dec.action = CornerStepDecision::Action::PivotAtCorner;
        return dec;
    }

    const double held_s = std::clamp(
        (ahead_720 - kCornerTapGlidePx720) / bidir_tap_px_per_s_720,
        kCornerTapMinS,
        kCornerTapMaxS);
    const double est_step_720 = estimate_bidirectional_tap_px_720(held_s);
    if ((ahead_720 - est_step_720) < -kCornerOvershootBackPx720) {
        at_corner = true;
        dec.action = CornerStepDecision::Action::PivotAtCorner;
        return dec;
    }

    if (++corner_steps > kMaxSteps) {
        corner_skip = true;
        return dec;
    }

    corner_slopes = std::move(slopes);
    last_tap_ahead_px = ahead_px;
    last_tap_held_s = held_s;
    last_tap_at_s = now_s;
    last_tap_after_pause = after_pause;
    last_step_cost_s = held_s + settle_s;
    dec.action = CornerStepDecision::Action::ForwardTap;
    dec.held_s = held_s;
    dec.est_px = est_step_720 * safe_scale;
    return dec;
}

YawSensitivity::YawSensitivity(std::optional<double> initial_px_per_deg) {
    if (initial_px_per_deg.has_value() && std::isfinite(*initial_px_per_deg) &&
        *initial_px_per_deg >= kYawMinPxPerDeg && *initial_px_per_deg <= kYawMaxPxPerDeg) {
        samples_.push_back(*initial_px_per_deg);
    }
}

std::optional<double> YawSensitivity::px_per_deg() const noexcept {
    if (samples_.empty()) {
        return std::nullopt;
    }
    std::vector<double> sorted = samples_;
    std::sort(sorted.begin(), sorted.end());
    const std::size_t n = sorted.size();
    return (n % 2 == 1) ? sorted[n / 2] : 0.5 * (sorted[n / 2 - 1] + sorted[n / 2]);
}

void YawSensitivity::reset() noexcept {
    samples_.clear();
}

std::optional<double> YawSensitivity::record(int dx, double step_deg) {
    const double adx = std::abs(static_cast<double>(dx));
    const double adeg = std::abs(step_deg);
    if (!std::isfinite(step_deg) || adx < static_cast<double>(kYawSampleMinDx) ||
        adeg < kYawSampleMinDeg || static_cast<double>(dx) * step_deg <= 0.0) {
        return std::nullopt;
    }
    const double sample = adx / adeg;
    if (!std::isfinite(sample) || sample < kYawMinPxPerDeg || sample > kYawMaxPxPerDeg) {
        return std::nullopt;
    }
    if (const auto cur = px_per_deg();
        cur.has_value() && adeg >= 10.0 &&
        (sample > (*cur) * kYawSensitivityResetRatio ||
         sample < (*cur) / kYawSensitivityResetRatio)) {
        samples_.clear();
    }
    samples_.push_back(sample);
    if (samples_.size() > kYawSensitivityWindow) {
        samples_.erase(samples_.begin(),
                       samples_.begin() + static_cast<std::ptrdiff_t>(samples_.size() - kYawSensitivityWindow));
    }
    return sample;
}

double unwrap_yaw_step_deg(double skew_before, double skew_after, int dx) noexcept {
    if (dx == 0 || !std::isfinite(skew_before) || !std::isfinite(skew_after)) {
        return 0.0;
    }
    const double move_sign = (dx > 0) ? 1.0 : -1.0;
    const double raw_fwd = move_sign * (skew_before - skew_after);
    double shifted = std::fmod(raw_fwd + kYawTurnWrapNegTolDeg, 90.0);
    if (shifted < 0.0) {
        shifted += 90.0;
    }
    const double fwd = shifted - kYawTurnWrapNegTolDeg;
    return move_sign * fwd;
}

std::optional<double> estimate_route_yaw_deg(const ImageView& frame,
                                             const CoordMapper* mapper,
                                             bool clock_free) {
    if (frame.empty() || frame.channels() != 3 || frame.width() < 32 || frame.height() < 32) {
        return std::nullopt;
    }
    Image wl = extract_soil_sandwich_white_line(frame, {}, mapper);
    if (wl.empty()) {
        return std::nullopt;
    }
    const int w = wl.width();
    const int h = wl.height();
    const ImageView wlv = wl.view();
    const int wl_count = common::mask_count_nonzero(wlv);
    if (wl_count < 40) {
        if (!clock_free) {
            return std::nullopt;
        }
        // clock_free 兜底：在白线掩膜极稀疏时直接对全图高对比亮线梯度投票（排除顶/底 HUD 与中心角色框）。
    }
    // 透视前缩比（720P 俯视网格步距约 93.5/100 ≈ 0.85，与上游 GRID_STEP_Y/GRID_STEP_X 对齐）。
    constexpr double kForeshorten = 0.85;
    constexpr double kMinCoherence = 0.35;
    double sum_cos = 0.0;
    double sum_sin = 0.0;
    double sum_w = 0.0;
    const int y0 = std::max(2, static_cast<int>(h * 0.14));
    const int y1 = std::min(h - 3, static_cast<int>(h * 0.86));
    const int x0 = std::max(2, static_cast<int>(w * 0.08));
    const int x1 = std::min(w - 3, static_cast<int>(w * 0.92));
    const int cx0 = static_cast<int>(w * 0.42);
    const int cx1 = static_cast<int>(w * 0.58);
    const int cy0 = static_cast<int>(h * 0.36);
    const int cy1 = static_cast<int>(h * 0.68);
    const int step = std::max(1, h / 360);

    auto luma = [&](int x, int y) -> double {
        const std::uint8_t* p = frame.row(y) + x * 3;
        return common::luma_rec601(p[0], p[1], p[2]);
    };

    const bool use_wl_gate = (wl_count >= 40);
    for (int y = y0; y <= y1; y += step) {
        for (int x = x0; x <= x1; x += step) {
            if (x >= cx0 && x <= cx1 && y >= cy0 && y <= cy1) continue;
            if (use_wl_gate) {
                bool near_wl = false;
                for (int dy = -6; dy <= 6 && !near_wl; dy += 3) {
                    const int ny = std::clamp(y + dy, 0, h - 1);
                    const std::uint8_t* wrow = wlv.row(ny);
                    for (int dx = -6; dx <= 6; dx += 3) {
                        const int nx = std::clamp(x + dx, 0, w - 1);
                        if (wrow[nx] != 0) {
                            near_wl = true;
                            break;
                        }
                    }
                }
                if (!near_wl) continue;
            }
            const double gx = -luma(x - 1, y - 1) + luma(x + 1, y - 1) -
                              2.0 * luma(x - 1, y) + 2.0 * luma(x + 1, y) -
                              luma(x - 1, y + 1) + luma(x + 1, y + 1);
            const double gy = -luma(x - 1, y - 1) - 2.0 * luma(x, y - 1) - luma(x + 1, y - 1) +
                              luma(x - 1, y + 1) + 2.0 * luma(x, y + 1) + luma(x + 1, y + 1);
            const double mag = std::hypot(gx, gy);
            if (mag < 28.0) continue;
            // 边缘切向 = (-gy, gx)，反透视前缩后 4 折编码。
            const double tx = -gy;
            const double ty = gx / kForeshorten;
            const double ang4 = 4.0 * std::atan2(ty, tx);
            sum_cos += mag * std::cos(ang4);
            sum_sin += mag * std::sin(ang4);
            sum_w += mag;
        }
    }
    if (sum_w <= 1e-6) {
        return std::nullopt;
    }
    const double coherence = std::hypot(sum_cos, sum_sin) / sum_w;
    if (coherence < kMinCoherence) {
        return std::nullopt;
    }
    const double deg = 0.25 * std::atan2(sum_sin, sum_cos) * (180.0 / kPi);
    if (!std::isfinite(deg)) {
        return std::nullopt;
    }
    return deg;
}

std::optional<double> align_camera_to_line_closed_loop(TaskContext& ctx,
                                                       VirtualJoystick& joy,
                                                       YawSensitivity& cal,
                                                       const SkewMeasureFn& skew_fn,
                                                       int max_iters,
                                                       double tol_deg,
                                                       const YawDragFn& drag_fn,
                                                       bool pitch_restore) {
    if (!skew_fn) {
        return std::nullopt;
    }
    std::optional<double> prev;
    std::optional<int> last_dx;
    std::optional<double> local_ppd;
    const int iters = std::max(1, max_iters);

    for (int i = 0; i < iters; ++i) {
        if (ctx.should_stop()) {
            return prev;
        }
        Image frame = [&]() {
            if (!ctx.frames) return Image{};
            auto r = ctx.frames->capture();
            return r.ok() ? std::move(r.value) : Image{};
        }();
        if (frame.empty()) {
            return prev;
        }
        const auto skew_opt = skew_fn(frame.view());
        if (!skew_opt.has_value() || !std::isfinite(*skew_opt)) {
            return prev;
        }
        const double skew = *skew_opt;
        if (prev.has_value() && last_dx.has_value()) {
            const double step_deg = unwrap_yaw_step_deg(*prev, skew, *last_dx);
            (void)cal.record(*last_dx, step_deg);
            if (!cal.px_per_deg().has_value() &&
                static_cast<double>(*last_dx) * step_deg > 0.0 &&
                std::abs(step_deg) >= kYawLocalSampleMinDeg) {
                const double est = std::abs(static_cast<double>(*last_dx)) / std::abs(step_deg);
                if (est >= kYawMinPxPerDeg && est <= kYawMaxPxPerDeg) {
                    local_ppd = est;
                }
            }
        }
        prev = skew;
        if (std::abs(skew) <= tol_deg) {
            if (pitch_restore && last_dx.has_value() && !ctx.should_stop()) {
                (void)lock_top_down_pitch(ctx, joy, 2);
                sleep_yaw_settle(ctx, 0.08);
            }
            return skew;
        }

        const auto eff_ppd = cal.px_per_deg().has_value() ? cal.px_per_deg() : local_ppd;
        int dx = 0;
        if (eff_ppd.has_value()) {
            const double step_deg_cmd =
                std::clamp(skew * kYawAlignDamping, -kYawTurnStepMaxDeg, kYawTurnStepMaxDeg);
            dx = static_cast<int>(std::lround(step_deg_cmd * (*eff_ppd)));
            const int cap = std::max(220, static_cast<int>(std::lround(kYawTurnStepMaxDeg * (*eff_ppd))));
            dx = std::clamp(dx, -cap, cap);
        } else {
            dx = static_cast<int>(std::lround(skew * kYawUnscaledAlignPxPerDeg));
            dx = std::clamp(dx, -kYawProbeDx, kYawProbeDx);
        }

        const int min_dx = min_yaw_dx(eff_ppd);
        if (std::abs(dx) < min_dx) {
            dx = (skew >= 0.0) ? min_dx : -min_dx;
        }
        if (!perform_yaw_drag(ctx, joy, dx, drag_fn)) {
            return prev;
        }
        last_dx = dx;
        sleep_yaw_settle(ctx, kYawCameraSettleS);
    }

    if (pitch_restore && !ctx.should_stop()) {
        (void)lock_top_down_pitch(ctx, joy, 2);
        sleep_yaw_settle(ctx, 0.08);
    }
    Image final_frame = [&]() {
        if (!ctx.frames) return Image{};
        auto r = ctx.frames->capture();
        return r.ok() ? std::move(r.value) : Image{};
    }();
    if (final_frame.empty()) {
        return prev;
    }
    const auto final_skew = skew_fn(final_frame.view());
    if (final_skew.has_value() && std::isfinite(*final_skew) && prev.has_value() && last_dx.has_value()) {
        (void)cal.record(*last_dx, unwrap_yaw_step_deg(*prev, *final_skew, *last_dx));
    }
    return final_skew.has_value() ? final_skew : prev;
}

std::optional<double> turn_quarter_closed_loop(TaskContext& ctx,
                                               VirtualJoystick& joy,
                                               int quarter_turns,
                                               YawSensitivity& cal,
                                               const SkewMeasureFn& skew_fn,
                                               const YawDragFn& drag_fn,
                                               bool pitch_restore) {
    if (quarter_turns == 0) {
        return align_camera_to_line_closed_loop(
            ctx, joy, cal, skew_fn, /*max_iters=*/4, kYawAlignTolDeg, drag_fn, pitch_restore);
    }

    const int turns = (std::abs(quarter_turns) >= 2) ? 2 : 1;
    const int sign = (quarter_turns > 0) ? 1 : -1;
    const double target_yaw = static_cast<double>(sign * turns) * 90.0;
    const double fallback_ppd = default_ppd_from_joy(joy);

    Image f0 = [&]() {
        if (!ctx.frames) return Image{};
        auto r = ctx.frames->capture();
        return r.ok() ? std::move(r.value) : Image{};
    }();
    const std::optional<double> s0 = (!f0.empty() && skew_fn) ? skew_fn(f0.view()) : std::nullopt;
    if (!s0.has_value() || !std::isfinite(*s0)) {
        const double ppd = cal.px_per_deg().value_or(fallback_ppd);
        const int open_dx = static_cast<int>(std::lround(target_yaw * ppd));
        if (!perform_yaw_drag(ctx, joy, open_dx, drag_fn) || ctx.should_stop()) {
            return std::nullopt;
        }
        sleep_yaw_settle(ctx, kYawCameraSettleS);
        if (pitch_restore && !ctx.should_stop()) {
            (void)lock_top_down_pitch(ctx, joy, 2);
        }
        return align_camera_to_line_closed_loop(
            ctx, joy, cal, skew_fn, /*max_iters=*/6, kYawAlignTolDeg, drag_fn, pitch_restore);
    }

    double yaw = -(*s0);
    const double start_yaw = yaw;
    double prev_skew = *s0;
    int probe_dx = kYawProbeDx;
    int probe_dx_acc = 0;
    double probe_deg_acc = 0.0;
    int total_dx = 0;
    int unmeasured_dx = 0;
    int missing_streak = 0;
    int stall_streak = 0;

    for (int step = 0; step < kYawTurnMaxSteps; ++step) {
        if (ctx.should_stop()) {
            return std::nullopt;
        }
        const double rem_deg = target_yaw - yaw;
        if (std::abs(rem_deg) <= kYawAlignTolDeg && unmeasured_dx == 0) {
            if (std::abs(yaw - start_yaw) >= 45.0) {
                (void)cal.record(total_dx, yaw - start_yaw);
            }
            break;
        }

        const int move_sign = (rem_deg >= 0.0) ? 1 : -1;
        const auto ppd = cal.px_per_deg();
        int dx = 0;
        if (unmeasured_dx != 0) {
            const int step_mag =
                !ppd.has_value()
                    ? kYawProbeDx
                    : std::clamp(static_cast<int>(std::lround(12.0 * (*ppd))), 16, kYawLowSensProbeMaxDx);
            dx = move_sign * step_mag;
        } else if (!ppd.has_value()) {
            dx = move_sign * probe_dx;
        } else {
            double step_deg_cmd = 0.0;
            if (std::abs(rem_deg) > kYawTurnStepMaxDeg) {
                step_deg_cmd = static_cast<double>(move_sign) * kYawTurnStepMaxDeg;
            } else if (std::abs(rem_deg) <= kYawTurnApproachDeg) {
                step_deg_cmd = rem_deg * 0.85;
            } else {
                step_deg_cmd = rem_deg * 0.92;
            }
            dx = static_cast<int>(std::lround(step_deg_cmd * (*ppd)));
            const int min_dx = min_yaw_dx(ppd);
            if (std::abs(dx) < min_dx) {
                dx = move_sign * min_dx;
            }
        }

        if (!perform_yaw_drag(ctx, joy, dx, drag_fn) || ctx.should_stop()) {
            return std::nullopt;
        }
        total_dx += dx;
        sleep_yaw_settle(ctx, kYawCameraSettleS);

        Image frame = [&]() {
            if (!ctx.frames) return Image{};
            auto r = ctx.frames->capture();
            return r.ok() ? std::move(r.value) : Image{};
        }();
        if (frame.empty()) {
            break;
        }
        const auto curr_skew = skew_fn(frame.view());
        if (!curr_skew.has_value() || !std::isfinite(*curr_skew)) {
            ++missing_streak;
            unmeasured_dx += dx;
            if (missing_streak >= 3) {
                const double est_ppd = cal.px_per_deg().value_or(fallback_ppd);
                yaw += static_cast<double>(unmeasured_dx) / est_ppd;
                unmeasured_dx = 0;
                const double leftover_deg = target_yaw - yaw;
                if (std::abs(leftover_deg) > kYawAlignTolDeg) {
                    const int leftover_dx = static_cast<int>(std::lround(leftover_deg * est_ppd));
                    if (!perform_yaw_drag(ctx, joy, leftover_dx, drag_fn) || ctx.should_stop()) {
                        return std::nullopt;
                    }
                    sleep_yaw_settle(ctx, kYawCameraSettleS);
                }
                break;
            }
            continue;
        }

        missing_streak = 0;
        const int eff_dx = unmeasured_dx + dx;
        unmeasured_dx = 0;
        const auto est_ppd_for_unwrap = cal.px_per_deg();
        double step_deg = 0.0;
        if (eff_dx != dx && est_ppd_for_unwrap.has_value() &&
            std::abs(static_cast<double>(eff_dx)) / (*est_ppd_for_unwrap) >= 60.0) {
            step_deg = static_cast<double>(eff_dx) / (*est_ppd_for_unwrap);
            yaw += step_deg;
            double delta = std::fmod(-(*curr_skew) - yaw + 45.0, 90.0);
            if (delta < 0.0) {
                delta += 90.0;
            }
            yaw += delta - 45.0;
        } else {
            step_deg = unwrap_yaw_step_deg(prev_skew, *curr_skew, eff_dx);
            (void)cal.record(eff_dx, step_deg);
            if (!cal.px_per_deg().has_value() && static_cast<double>(eff_dx) * step_deg > 0.0) {
                probe_dx_acc += std::abs(eff_dx);
                probe_deg_acc += std::abs(step_deg);
                if (probe_deg_acc >= kYawSampleMinDeg) {
                    (void)cal.record(probe_dx_acc, probe_deg_acc);
                } else if (std::abs(step_deg) < 4.5) {
                    probe_dx = std::min(
                        kYawLowSensProbeMaxDx,
                        static_cast<int>(std::lround(static_cast<double>(probe_dx) * 2.2)));
                }
            }
            yaw += step_deg;
        }

        prev_skew = *curr_skew;

        if (std::abs(step_deg) < 0.8) {
            if (++stall_streak >= 3) {
                break;
            }
        } else {
            stall_streak = 0;
        }
    }

    if (ctx.should_stop()) {
        return std::nullopt;
    }
    if (pitch_restore) {
        (void)lock_top_down_pitch(ctx, joy, 2);
    }
    return align_camera_to_line_closed_loop(
        ctx, joy, cal, skew_fn, /*max_iters=*/6, kYawAlignTolDeg, drag_fn, pitch_restore);
}

bool looks_like_corner_180_overshoot(double ahead_px,
                                     double behind_px,
                                     bool opposite_branch_at_feet,
                                     bool expected_back_branch_at_feet,
                                     int quarter_turn,
                                     double leg_goes_on_px) noexcept {
    if (quarter_turn == 0 || std::abs(quarter_turn) >= 2) {
        return false;
    }
    return ahead_px >= leg_goes_on_px && behind_px < leg_goes_on_px &&
           opposite_branch_at_feet && !expected_back_branch_at_feet;
}

} // namespace petit
