#include "petit/coastal/smooth_turn_servo.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace petit::coastal {

SmoothYawCoalescer::SmoothYawCoalescer(CameraTurnTimingProfile profile) noexcept
    : profile_(profile) {
    profile_.start_dwell_ms = std::max(CameraTurnTimingProfile::kMinStartDwellMs, profile_.start_dwell_ms);
    profile_.end_dwell_ms = std::max(CameraTurnTimingProfile::kMinEndDwellMs, profile_.end_dwell_ms);
    profile_.segment_gap_ms = std::max(CameraTurnTimingProfile::kMinSegmentGapMs, profile_.segment_gap_ms);
    profile_.max_yaw_rate_px720_s = std::clamp(profile_.max_yaw_rate_px720_s, 120.0, 2400.0);
    profile_.max_yaw_accel_px720_s2 = std::clamp(profile_.max_yaw_accel_px720_s2, 400.0, 12000.0);
    profile_.max_stroke_dx_720 = std::clamp(profile_.max_stroke_dx_720, 40.0, 260.0);
}

SmallYawMergeCommand SmoothYawCoalescer::plan(double requested_dx_720, double dt_s) noexcept {
    SmallYawMergeCommand out{};
    const double eff_dt = std::clamp(dt_s, 0.016, 0.50);
    if (std::abs(requested_dx_720) < 0.5) {
        current_rate_px720_s_ = 0.0;
        out.merge_in_same_contact = contact_active_;
        out.remaining_contact_budget_720 = std::max(0.0, profile_.max_stroke_dx_720 - std::abs(accum_dx_720_));
        return out;
    }

    const double sign = (requested_dx_720 >= 0.0) ? 1.0 : -1.0;
    const double req_mag = std::abs(requested_dx_720);
    // 按最大角加速度限制单拍速率抬升，再由最大角速度封顶，防镜头突跳。
    const double prev_same_dir_rate = (current_rate_px720_s_ * sign > 0.0) ? std::abs(current_rate_px720_s_) : 0.0;
    const double max_next_rate =
        std::min(profile_.max_yaw_rate_px720_s, prev_same_dir_rate + profile_.max_yaw_accel_px720_s2 * eff_dt);
    const double max_step_dx = std::max(8.0, max_next_rate * eff_dt);
    const double clamped_mag = std::min(req_mag, max_step_dx);
    const double clamped_dx = sign * clamped_mag;

    const double next_accum = accum_dx_720_ + clamped_dx;
    const bool exceeds_boundary = std::abs(next_accum) > profile_.max_stroke_dx_720;

    out.clamped_dx_720 = clamped_dx;
    out.expected_yaw_deg = clamped_dx * profile_.deg_per_px_720;
    const double speed = std::max(120.0, std::min(profile_.max_yaw_rate_px720_s, max_next_rate));
    out.planned_duration_ms = std::max(20.0, (clamped_mag / speed) * 1000.0);

    if (exceeds_boundary) {
        out.merge_in_same_contact = false;
        out.need_boundary_reset = true;
        out.remaining_contact_budget_720 = 0.0;
    } else {
        out.merge_in_same_contact = contact_active_;
        out.need_boundary_reset = false;
        accum_dx_720_ = next_accum;
        current_rate_px720_s_ = clamped_dx / eff_dt;
        contact_active_ = true;
        out.remaining_contact_budget_720 = std::max(0.0, profile_.max_stroke_dx_720 - std::abs(accum_dx_720_));
    }
    return out;
}

void SmoothYawCoalescer::notify_boundary_reset() noexcept {
    accum_dx_720_ = 0.0;
    current_rate_px720_s_ = 0.0;
    contact_active_ = false;
}

void SmoothYawCoalescer::reset() noexcept {
    notify_boundary_reset();
}

double score_turn_candidate(int ocean_px_720,
                            double ahead_water_ratio,
                            bool has_ahead_coast,
                            std::optional<double> steer_err_x_720) noexcept {
    const double base = std::min(static_cast<double>(std::max(0, ocean_px_720)), 180000.0);
    const double ahead_bonus = has_ahead_coast ? 60000.0 : 0.0;
    const double err_pen = steer_err_x_720.has_value() ? (std::abs(*steer_err_x_720) * 60.0) : 20000.0;
    const double aw = std::max(0.0, ahead_water_ratio);
    const double ahead_pen = 60000.0 * std::min(1.0, aw) + 80000.0 * std::max(0.0, aw - 0.28);
    return base + ahead_bonus - err_pen - ahead_pen;
}

MainSmoothTurnServo::MainSmoothTurnServo(OceanSide old_ocean_side,
                                         MainSmoothTurnConfig cfg,
                                         bool close_to_rock,
                                         OceanSide prefer_side_override)
    : old_side_(old_ocean_side == OceanSide::Left ? OceanSide::Left : OceanSide::Right),
      new_side_((prefer_side_override == OceanSide::Left || prefer_side_override == OceanSide::Right)
                    ? prefer_side_override
                    : (old_side_ == OceanSide::Left ? OceanSide::Right : OceanSide::Left)),
      // 始终向旧海侧扫过开阔海面掉头，避免转镜擦过内陆岩壁丢海。
      turn_sign_(old_side_ == OceanSide::Left ? -1 : 1),
      cfg_(cfg) {
    reset(close_to_rock);
}

void MainSmoothTurnServo::reset(bool close_to_rock) noexcept {
    stage_ = close_to_rock ? MainSmoothTurnAction::Backoff : MainSmoothTurnAction::Yaw;
    net_yaw_dx_ = 0;
    max_progress_yaw_dx_ = 0;
    total_abs_dx_ = 0;
    step_count_ = 0;
    reverse_adjusts_ = 0;
    edge_confirm_streak_ = 0;
    short_turn_rejections_ = 0;
    inland_gate_rejections_ = 0;
    best_target_.reset();
    best_any_.reset();
    locked_side_ = OceanSide::None;
    start_at_s_.reset();
    last_obs_s_.reset();
    last_step_dt_s_ = 0.0;
    last_reason_.clear();
    rollback_goal_.reset();
}

bool MainSmoothTurnServo::can_lock_at_progress() const noexcept {
    const int prog = progress_yaw_dx();
    return prog >= cfg_.min_turn_dx ||
           (max_progress_yaw_dx_ >= cfg_.min_turn_dx && reverse_adjusts_ > 0);
}

SmoothTurnTelemetry MainSmoothTurnServo::telemetry() const noexcept {
    SmoothTurnTelemetry tel{};
    tel.step_count = step_count_;
    tel.net_yaw_dx = net_yaw_dx_;
    tel.progress_yaw_dx = progress_yaw_dx();
    tel.expected_yaw_deg = static_cast<double>(net_yaw_dx_) * cfg_.deg_per_px_720;
    if (start_at_s_.has_value() && last_obs_s_.has_value()) {
        tel.total_elapsed_s = std::max(0.0, *last_obs_s_ - *start_at_s_);
    }
    tel.last_step_dt_s = last_step_dt_s_;
    tel.short_turn_rejections = short_turn_rejections_;
    tel.inland_gate_rejections = inland_gate_rejections_;
    tel.reverse_adjusts = reverse_adjusts_;
    tel.locked = (stage_ == MainSmoothTurnAction::Locked && locked_side_ != OceanSide::None);
    tel.last_reason = last_reason_;
    return tel;
}

MainSmoothTurnStep MainSmoothTurnServo::invalidate_lock(std::string reason) {
    stage_ = MainSmoothTurnAction::Fallback;
    locked_side_ = OceanSide::None;
    rollback_goal_.reset();
    last_reason_ = reason;
    MainSmoothTurnStep out{};
    out.action = MainSmoothTurnAction::Fallback;
    out.target_side = OceanSide::None;
    out.total_yaw_dx = net_yaw_dx_;
    out.reason = std::move(reason);
    return out;
}

MainSmoothTurnStep MainSmoothTurnServo::enter_rollback() {
    // 仅允许回拉到已确认翻面的目标侧候选，严禁回拉到 old_side_ 导致重新撞回同一障碍。
    if (best_target_.has_value() && best_target_->side != old_side_ &&
        best_target_->side != OceanSide::None) {
        rollback_goal_ = RollbackGoal{best_target_->yaw_dx, best_target_->side, "rollback_best_target"};
        stage_ = MainSmoothTurnAction::Rollback;
        return step_rollback();
    }
    stage_ = MainSmoothTurnAction::Fallback;
    locked_side_ = OceanSide::None;
    last_reason_ = best_any_.has_value() ? "no_target_side_ocean" : "no_ocean_seen";
    MainSmoothTurnStep out{};
    out.action = MainSmoothTurnAction::Fallback;
    out.target_side = OceanSide::None;
    out.total_yaw_dx = net_yaw_dx_;
    out.reason = last_reason_;
    return out;
}

MainSmoothTurnStep MainSmoothTurnServo::step_rollback() {
    if (!rollback_goal_.has_value()) {
        return invalidate_lock("missing_rollback_goal");
    }
    const int delta = rollback_goal_->target_yaw - net_yaw_dx_;
    if (delta == 0) {
        stage_ = MainSmoothTurnAction::Locked;
        locked_side_ = rollback_goal_->side;
        last_reason_ = rollback_goal_->reason;
        MainSmoothTurnStep out{};
        out.action = MainSmoothTurnAction::Locked;
        out.yaw_dx = 0;
        out.target_side = rollback_goal_->side;
        out.total_yaw_dx = net_yaw_dx_;
        out.reason = rollback_goal_->reason;
        return out;
    }
    const int max_step = std::max(1, cfg_.rollback_max_step_dx);
    const int mag = std::min(std::abs(delta), max_step);
    const int dx = (delta > 0) ? mag : -mag;
    net_yaw_dx_ += dx;
    total_abs_dx_ += mag;
    ++step_count_;
    last_reason_ = rollback_goal_->reason;

    MainSmoothTurnStep out{};
    out.action = MainSmoothTurnAction::Rollback;
    out.yaw_dx = dx;
    out.target_side = rollback_goal_->side;
    out.total_yaw_dx = net_yaw_dx_;
    out.reason = rollback_goal_->reason;
    return out;
}

std::optional<std::pair<int, std::string>> MainSmoothTurnServo::compute_s_curve_dx(
    OceanSide obs_side,
    bool has_ahead_coast,
    std::optional<double> steer_err_x_720,
    double inland_ocean_ratio) {
    const int prog = std::max(0, progress_yaw_dx());
    const bool in_converge = (prog >= cfg_.converge_start_dx) || (reverse_adjusts_ > 0);

    // 内陆侧仍有海面说明尚未彻底翻离旧岸，禁止提前进入反向微修或收敛锁死。
    if (in_converge && (obs_side == new_side_ || has_ahead_coast) &&
        steer_err_x_720.has_value() && inland_ocean_ratio < cfg_.max_inland_ocean_ratio) {
        const double err = *steer_err_x_720;
        if (err * static_cast<double>(turn_sign_) < 0.0) {
            if (reverse_adjusts_ >= cfg_.max_reverse_adjusts) {
                return std::nullopt;
            }
            ++reverse_adjusts_;
            int mag = static_cast<int>(std::lround(std::abs(err) * cfg_.fine_kp));
            mag = std::clamp(mag, cfg_.reverse_min_dx, cfg_.reverse_max_dx);
            return std::make_pair(-turn_sign_ * mag, std::string("fine_reverse_adjust"));
        }
        int mag = static_cast<int>(std::lround(std::abs(err) * cfg_.fine_kp));
        mag = std::clamp(mag, cfg_.fine_min_dx, cfg_.fine_max_dx);
        const int rem = cfg_.max_total_dx - prog;
        if (rem > 0) {
            mag = std::min(mag, std::max(1, rem));
        }
        return std::make_pair(turn_sign_ * mag, std::string("fine_converge"));
    }

    int mag = cfg_.late_search_dx;
    std::string tag = "search_slow";
    if (prog < cfg_.ramp_end_dx) {
        const double ratio = static_cast<double>(prog) / static_cast<double>(std::max(1, cfg_.ramp_end_dx));
        mag = static_cast<int>(std::lround(cfg_.ramp_min_dx + (cfg_.ramp_max_dx - cfg_.ramp_min_dx) * ratio));
        tag = "ramp_up";
    } else if (prog < cfg_.cruise_end_dx) {
        mag = cfg_.cruise_dx;
        tag = "cruise";
    }

    const int rem = cfg_.max_total_dx - prog;
    if (rem > 0) {
        mag = std::min(mag, rem);
    }
    return std::make_pair(turn_sign_ * std::max(1, mag), std::move(tag));
}

MainSmoothTurnStep MainSmoothTurnServo::step(const MainSmoothTurnObservation& obs) {
    if (last_obs_s_.has_value()) {
        last_step_dt_s_ = std::max(0.0, obs.now_s - *last_obs_s_);
    }
    last_obs_s_ = obs.now_s;

    if (stage_ == MainSmoothTurnAction::Locked) {
        last_reason_ = "already_locked";
        return {MainSmoothTurnAction::Locked, 0, 0.0, locked_side_, net_yaw_dx_, last_reason_};
    }
    if (stage_ == MainSmoothTurnAction::Fallback) {
        last_reason_ = "no_ocean_seen";
        return {MainSmoothTurnAction::Fallback, 0, 0.0, OceanSide::None, net_yaw_dx_, last_reason_};
    }
    if (stage_ == MainSmoothTurnAction::Backoff) {
        stage_ = MainSmoothTurnAction::Yaw;
        last_reason_ = "close_to_rock_backoff";
        return {MainSmoothTurnAction::Backoff, 0, cfg_.backoff_s, new_side_, 0, last_reason_};
    }
    if (stage_ == MainSmoothTurnAction::Rollback) {
        return step_rollback();
    }

    if (!start_at_s_.has_value()) {
        start_at_s_ = obs.now_s;
    }
    const double elapsed = obs.now_s - *start_at_s_;
    const int prog = progress_yaw_dx();
    if (prog > max_progress_yaw_dx_) {
        max_progress_yaw_dx_ = prog;
    }

    const bool lock_gate_open = can_lock_at_progress();
    if (lock_gate_open) {
        if (obs.ocean_px_720 >= cfg_.min_ocean_px &&
            (obs.obs_side == OceanSide::Left || obs.obs_side == OceanSide::Right)) {
            if (obs.obs_side == new_side_) {
                const double sc_t = score_turn_candidate(
                    obs.ocean_px_720, obs.ahead_water_ratio, obs.has_ahead_coast, obs.steer_err_x_720);
                if (!best_target_.has_value() || sc_t > best_target_->score) {
                    best_target_ = ScoredCandidate{sc_t, net_yaw_dx_, obs.obs_side};
                }
                if (!best_any_.has_value() || sc_t > best_any_->score) {
                    best_any_ = ScoredCandidate{sc_t, net_yaw_dx_, obs.obs_side};
                }
            } else {
                const bool a_ahead = obs.any_has_ahead_coast.value_or(obs.has_ahead_coast);
                const auto a_err = obs.any_steer_err_x_720.has_value() ? obs.any_steer_err_x_720
                                                                       : obs.steer_err_x_720;
                const double sc_a =
                    score_turn_candidate(obs.ocean_px_720, obs.ahead_water_ratio, a_ahead, a_err);
                if (!best_any_.has_value() || sc_a > best_any_->score) {
                    best_any_ = ScoredCandidate{sc_a, net_yaw_dx_, obs.obs_side};
                }
            }
        }

        const bool inland_blocked =
            obs.obs_side == new_side_ &&
            obs.has_ahead_coast &&
            obs.steer_err_x_720.has_value() &&
            obs.ahead_water_ratio <= cfg_.max_ahead_water &&
            obs.inland_ocean_ratio >= cfg_.max_inland_ocean_ratio;
        if (inland_blocked) {
            ++inland_gate_rejections_;
        }

        const bool basic_ok =
            obs.obs_side == new_side_ &&
            obs.has_ahead_coast &&
            obs.steer_err_x_720.has_value() &&
            obs.ahead_water_ratio <= cfg_.max_ahead_water &&
            obs.inland_ocean_ratio < cfg_.max_inland_ocean_ratio;

        if (basic_ok) {
            const double abs_err = std::abs(*obs.steer_err_x_720);
            if (abs_err <= cfg_.tight_err_px) {
                stage_ = MainSmoothTurnAction::Locked;
                locked_side_ = new_side_;
                last_reason_ = "tight_lock";
                return {MainSmoothTurnAction::Locked, 0, 0.0, new_side_, net_yaw_dx_, last_reason_};
            }
            if (abs_err <= cfg_.edge_err_px) {
                ++edge_confirm_streak_;
                if (edge_confirm_streak_ >= std::max(1, cfg_.edge_confirm_frames)) {
                    stage_ = MainSmoothTurnAction::Locked;
                    locked_side_ = new_side_;
                    last_reason_ = "edge_confirmed_lock";
                    return {MainSmoothTurnAction::Locked, 0, 0.0, new_side_, net_yaw_dx_, last_reason_};
                }
                last_reason_ = "edge_confirm_wait";
                return {MainSmoothTurnAction::Yaw, 0, 0.0, new_side_, net_yaw_dx_, last_reason_};
            }
        }
        edge_confirm_streak_ = 0;
    } else if (obs.obs_side == new_side_ &&
               obs.has_ahead_coast &&
               obs.steer_err_x_720.has_value() &&
               std::abs(*obs.steer_err_x_720) <= cfg_.edge_err_px &&
               obs.ahead_water_ratio <= cfg_.max_ahead_water &&
               obs.inland_ocean_ratio < cfg_.max_inland_ocean_ratio) {
        // 旋转净位移未过 min_turn_dx(580) 门限时拒绝伪判锁定并记账。
        ++short_turn_rejections_;
    }

    const int max_abs_budget = static_cast<int>(std::lround(cfg_.max_total_dx * 1.35));
    if (prog >= cfg_.max_total_dx || elapsed >= cfg_.max_duration_s || total_abs_dx_ >= max_abs_budget) {
        return enter_rollback();
    }

    const auto cmd = compute_s_curve_dx(
        obs.obs_side, obs.has_ahead_coast, obs.steer_err_x_720, obs.inland_ocean_ratio);
    if (!cmd.has_value()) {
        return enter_rollback();
    }

    const int dx = cmd->first;
    net_yaw_dx_ += dx;
    total_abs_dx_ += std::abs(dx);
    ++step_count_;
    last_reason_ = cmd->second;
    return {MainSmoothTurnAction::Yaw, dx, 0.0, new_side_, net_yaw_dx_, cmd->second};
}

double compute_sky_filtered_ocean_ratio(const ImageView& frame_bgr,
                                        const ImageView& ocean_mask,
                                        double exclude_top_frac,
                                        bool filter_sky) {
    if (ocean_mask.empty() || ocean_mask.channels() != 1) {
        return 0.0;
    }
    const int oh = ocean_mask.height();
    const int ow = ocean_mask.width();
    const double frac = std::clamp(exclude_top_frac, 0.0, 0.95);
    const int y0 = (frac > 0.0) ? static_cast<int>(std::lround(oh * frac)) : 0;
    if (y0 >= oh || ow <= 0) {
        return 0.0;
    }

    const bool can_filter_sky = filter_sky && !frame_bgr.empty() && frame_bgr.channels() >= 3;
    int valid_ocean = 0;
    const int total = (oh - y0) * ow;

    for (int my = y0; my < oh; ++my) {
        const std::uint8_t* mrow = ocean_mask.row(my);
        const int fy = can_filter_sky
                           ? std::clamp(static_cast<int>((static_cast<long long>(my) * frame_bgr.height()) / oh),
                                        0,
                                        frame_bgr.height() - 1)
                           : 0;
        const std::uint8_t* frow = can_filter_sky ? frame_bgr.row(fy) : nullptr;
        for (int mx = 0; mx < ow; ++mx) {
            if (mrow[mx] == 0) {
                continue;
            }
            if (can_filter_sky) {
                const int fx = std::clamp(static_cast<int>((static_cast<long long>(mx) * frame_bgr.width()) / ow),
                                          0,
                                          frame_bgr.width() - 1);
                const std::uint8_t* px = frow + static_cast<std::size_t>(fx) * static_cast<std::size_t>(frame_bgr.channels());
                std::uint8_t h = 0;
                std::uint8_t s = 0;
                std::uint8_t v = 0;
                bgr_to_hsv_pixel(px[0], px[1], px[2], h, s, v);
                if (h >= 92 && h <= 122 && s <= 115 && v >= 210) {
                    continue;
                }
            }
            ++valid_ocean;
        }
    }
    return static_cast<double>(valid_ocean) / static_cast<double>(std::max(1, total));
}

int rewind_scan_steps(int best_step, int total_steps) noexcept {
    const int n = std::max(1, total_steps);
    const int clamped = std::clamp(best_step, 1, n);
    return n - clamped;
}

std::vector<MobileCameraStroke> split_mobile_yaw_strokes(int total_yaw_dx_720,
                                                         const CoordMapper* mapper,
                                                         int max_stroke_dx_720) {
    std::vector<MobileCameraStroke> strokes;
    if (total_yaw_dx_720 == 0) {
        return strokes;
    }

    const int cap_720 = std::clamp(max_stroke_dx_720, 40, 260);
    const double s = (mapper != nullptr && mapper->scale() > 0.0) ? mapper->scale() : 1.0;
    const Rect safe = (mapper != nullptr) ? mapper->safe_rect() : Rect{0, 0, 1280, 720};
    Point origin = {660, 290};
    if (mapper != nullptr && mapper->has_point("camera_drag_center")) {
        origin = mapper->point("camera_drag_center");
    } else if (mapper != nullptr) {
        origin = {safe.x + static_cast<int>(std::lround(660.0 * s)),
                  safe.y + static_cast<int>(std::lround(290.0 * s))};
    }

    const int x0 = std::clamp(origin.x, safe.x + 16, std::max(safe.x + 16, safe.right() - 16));
    const int y0 = std::clamp(origin.y, safe.y + 16, std::max(safe.y + 16, safe.bottom() - 16));

    const int abs_total = std::abs(total_yaw_dx_720);
    const int sign = (total_yaw_dx_720 > 0) ? 1 : -1;
    const int count = (abs_total + cap_720 - 1) / cap_720;
    const int base_mag = abs_total / count;
    const int remainder = abs_total % count;

    CameraTurnTimingProfile prof{};
    strokes.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        // 均匀分摊整数余数，保证多段回正/掉头累计零漂移。
        const int seg_720 = sign * (base_mag + (i < remainder ? 1 : 0));
        const int seg_px = static_cast<int>(std::lround(static_cast<double>(seg_720) * s));
        const int x1 = std::clamp(x0 + seg_px, safe.x + 8, std::max(safe.x + 8, safe.right() - 8));
        const int abs_seg = std::abs(seg_720);
        const bool is_last = (i + 1 == count);
        MobileCameraStroke st{};
        st.start_px = {x0, y0};
        st.end_px = {x1, y0};
        st.yaw_dx_720 = seg_720;
        st.interp_steps = (abs_seg >= 60) ? 8 : 6;
        st.expected_yaw_deg = static_cast<double>(seg_720) * prof.deg_per_px_720;
        st.start_dwell_ms = prof.start_dwell_ms;
        st.move_duration_ms = (abs_seg >= 80) ? 200.0 : 140.0;
        st.end_dwell_ms = prof.end_dwell_ms;
        st.post_segment_gap_ms = is_last ? 0.0 : prof.segment_gap_ms;
        st.triggers_boundary_reset = !is_last;
        strokes.push_back(st);
    }
    return strokes;
}

} // namespace petit::coastal
