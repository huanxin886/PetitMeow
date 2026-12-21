#include "petit/line_route.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numbers>
#include <vector>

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
    joy.release_all(TouchReleaseReason::SharpTurn);
    int rem = dx;
    constexpr int kChunkMaxPx = 260;
    while (rem != 0 && !ctx.should_stop()) {
        const int chunk = std::clamp(rem, -kChunkMaxPx, kChunkMaxPx);
        if (!joy.drag_camera(static_cast<double>(chunk), 0.0, 6, 0.018, /*resume_move=*/false)) {
            return false;
        }
        rem -= chunk;
        if (rem != 0 && ctx.clock) {
            ctx.clock->sleep_s(0.055);
        }
    }
    return !ctx.should_stop();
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

} // namespace

std::optional<double> white_line_corner_leg_slope(const LineObservation& obs,
                                                  std::optional<Point> player_xy,
                                                  double min_run_px,
                                                  double max_slope) {
    if (obs.status != RouteStatus::Follow || !obs.target_xy.has_value() || !obs.preview_xy.has_value()) {
        return std::nullopt;
    }
    const double px_x = static_cast<double>(player_xy.has_value() ? player_xy->x : obs.feet.x);
    const double tx = static_cast<double>(obs.target_xy->x);
    const double ty = static_cast<double>(obs.target_xy->y);
    const double qx = static_cast<double>(obs.preview_xy->x);
    const double qy = static_cast<double>(obs.preview_xy->y);
    const double run = qx - tx;
    if (std::abs(run) < min_run_px || (tx - px_x) * run < 0.0) {
        return std::nullopt;
    }
    const double slope = (qy - ty) / run;
    if (!std::isfinite(slope) || std::abs(slope) > max_slope) {
        return std::nullopt;
    }
    return slope;
}

std::optional<double> white_line_corner_ahead_px(const LineObservation& obs,
                                                 std::optional<Point> player_xy,
                                                 std::optional<double> leg_slope,
                                                 double min_run_px,
                                                 double max_slope) {
    const auto slope = white_line_corner_leg_slope(obs, player_xy, min_run_px, max_slope);
    if (!slope.has_value()) {
        return std::nullopt;
    }
    const Point feet_pt = player_xy.value_or(obs.feet);
    const double px_x = static_cast<double>(feet_pt.x);
    const double px_y = static_cast<double>(feet_pt.y);
    const double tx = static_cast<double>(obs.target_xy->x);
    const double ty = static_cast<double>(obs.target_xy->y);
    const double use_slope = leg_slope.value_or(*slope);
    return px_y - (ty + (px_x - tx) * use_slope);
}

void WhiteLineCornerApproachState::reset_on_lost_or_dead_end() noexcept {
    last_tap_ahead_px.reset();
    last_tap_held_s = 0.0;
    corner_slopes.clear();
    at_corner = false;
}

void WhiteLineCornerApproachState::reset_after_pause() noexcept {
    last_tap_ahead_px.reset();
    last_tap_held_s = 0.0;
    corner_slopes.clear();
}

std::optional<double> WhiteLineCornerApproachState::evaluate_step(const LineObservation& obs,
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
        slopes.push_back(*slope);
    }
    corner_slopes.clear();

    std::optional<double> ahead;
    if (slope.has_value()) {
        std::vector<double> with_level = slopes;
        with_level.push_back(0.0);
        std::sort(with_level.begin(), with_level.end());
        const size_t n = with_level.size();
        const double med_slope =
            (n % 2 == 1) ? with_level[n / 2] : 0.5 * (with_level[n / 2 - 1] + with_level[n / 2]);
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
    int wl_count = 0;
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* row = wlv.row(y);
        for (int x = 0; x < w; ++x) {
            if (row[x] != 0) ++wl_count;
        }
    }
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
        return 0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2];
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
