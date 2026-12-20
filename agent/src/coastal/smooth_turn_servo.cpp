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


// ---- 平滑连续巡航偏航与前向解耦控制器实现 ----

namespace {

constexpr double kPiD = 3.14159265358979323846;

constexpr double kForwardWalkRad = -kPiD * 0.5;

inline double deg_to_rad(double d) noexcept { return d * kPiD / 180.0; }

// 海侧方向符号：左海向海为负转（左），右海向海为正转（右），未知侧返回 0 表示不叠加偏置。
inline double seaward_sign(OceanSide side) noexcept {
    if (side == OceanSide::Left) return -1.0;
    if (side == OceanSide::Right) return 1.0;
    return 0.0;
}

inline double clampd(double v, double lo, double hi) noexcept {
    return v < lo ? lo : (v > hi ? hi : v);
}

} // namespace

CoastalCruiseYawController::CoastalCruiseYawController(CoastalCruiseYawConfig cfg) noexcept
    : cfg_(cfg) {}

void CoastalCruiseYawController::reset() noexcept {
    smoothed_bearing_deg_.reset();
    prev_dx_px_.reset();
    held_streak_ = 0;
    last_out_ = CoastalCruiseYawOutput{};
}

CoastalCruiseYawOutput CoastalCruiseYawController::step(const CoastalCruiseYawInput& in) noexcept {
    CoastalCruiseYawOutput out{};
    const double raw_b = in.bearing_deg;

    // 紧急判据：大曲率同向弯、帧间剧烈突变、前方走廊偏高水体，或（侧滑模式）视野海面占比过低时抬 alpha 压相位滞后。
    const bool ema_exists = smoothed_bearing_deg_.has_value();
    const bool same_sign = ema_exists && (raw_b * (*smoothed_bearing_deg_) > 0.0);
    const bool low_ocean_urgent =
        cfg_.collider_slide_mode && (in.ocean_ratio >= 0.0) && (in.ocean_ratio < 0.18);
    const bool urgent = std::abs(raw_b) >= cfg_.urgent_switch_deg ||
                        (same_sign && std::abs(raw_b - *smoothed_bearing_deg_) >= cfg_.urgent_jump_deg) ||
                        in.ahead_corridor_water_ratio >= cfg_.corridor_water_threshold ||
                        (!cfg_.collider_slide_mode && in.feet_water_ratio >= cfg_.feet_water_safe) ||
                        low_ocean_urgent;
    const double alpha = urgent ? cfg_.alpha_urgent : cfg_.alpha_steady;
    const double sm = ema_exists ? (alpha * raw_b + (1.0 - alpha) * (*smoothed_bearing_deg_)) : raw_b;
    smoothed_bearing_deg_ = sm;

    const double sea_sign = seaward_sign(in.ocean_side);
    const bool near_obstacle = in.pier_nearby || in.pier_early_warning || in.boulder_ahead;

    // 贴边距离偏航项 + 视野海面占比闭环：
    // - 侧滑模式：彻底撤除防踩水向陆推，允许紧贴深海碰撞体侧滑；离水线稍远或海面占比低于目标带即向海拉回，
    //   仅当海面过满或前方走廊水墙逼近时才温和向陆切顺防怼墙。
    // - 经典模式：保留原有 min_safe_dist_px / feet_water_safe 向陆避水逻辑。
    double dist_bias = 0.0;
    double ocean_area_bias = 0.0;
    const bool water_too_close =
        !cfg_.collider_slide_mode &&
        ((in.eff_water_dist_px < cfg_.min_safe_dist_px) ||
         (in.feet_water_ratio >= cfg_.feet_water_safe) ||
         in.too_close_to_water);
    if (sea_sign == 0.0) {
        dist_bias = 0.0;
        ocean_area_bias = 0.0;
    } else if (cfg_.collider_slide_mode) {
        if (!near_obstacle && in.ahead_corridor_water_ratio < cfg_.slide_corridor_relief_thr) {
            const double excess = in.eff_water_dist_px - cfg_.slide_target_dist_px - 8.0;
            if (excess > 0.0) {
                dist_bias = clampd(excess * cfg_.dist_yaw_gain, 0.0, cfg_.dist_yaw_max_deg) * sea_sign;
            }
        }
        if (in.ocean_ratio >= 0.0) {
            const double low_floor = std::max(cfg_.ocean_ratio_min_target, 0.34);
            const double oab_aw_cap =
                (in.ocean_ratio < 0.30) ? std::max(cfg_.slide_corridor_relief_thr, 0.44)
                                        : cfg_.slide_corridor_relief_thr;
            if (!in.pier_early_warning && in.ocean_ratio < low_floor &&
                in.ahead_corridor_water_ratio < oab_aw_cap) {
                const double deficit = low_floor - in.ocean_ratio;
                const double obs_scale = (in.pier_nearby || in.boulder_ahead) ? 0.75 : 1.0;
                ocean_area_bias =
                    clampd(deficit * cfg_.ocean_ratio_low_gain * obs_scale, 0.0, cfg_.ocean_ratio_low_max_deg) *
                    sea_sign;
            } else if (!near_obstacle && in.ocean_ratio > cfg_.ocean_ratio_max_target) {
                const double surplus = in.ocean_ratio - cfg_.ocean_ratio_max_target;
                ocean_area_bias =
                    -clampd(surplus * cfg_.ocean_ratio_high_gain, 0.0, cfg_.ocean_ratio_high_max_deg) * sea_sign;
            }
        }
    } else if (near_obstacle) {
        dist_bias = 0.0;
        ocean_area_bias = 0.0;
    } else if (water_too_close) {
        // 越贴水线偏置越强，封顶 14 度，避免过冲回摆。
        const double shortage = std::max(0.0, cfg_.min_safe_dist_px - in.eff_water_dist_px);
        const double mag = clampd(cfg_.inland_bias_min_deg + shortage * 0.08 +
                                      std::max(0.0, in.feet_water_ratio - cfg_.feet_water_safe) * 40.0,
                                  cfg_.inland_bias_min_deg, cfg_.inland_bias_max_deg);
        dist_bias = -mag * sea_sign;
    } else {
        // 死区基准不低于 min_safe_dist_px，避免 target_lane_px < min_safe_dist_px 时死区坍缩成 0 导致直岸高频向海/向陆拉锯。
        const double lane_base_px = std::max(in.target_lane_px, cfg_.min_safe_dist_px);
        const double excess = in.eff_water_dist_px - lane_base_px - cfg_.lane_deadband_px;
        if (excess > 0.0) {
            dist_bias = clampd(excess * cfg_.dist_yaw_gain, 0.0, cfg_.dist_yaw_max_deg) * sea_sign;
        }
    }

    // 凸湾/弯道曲率前馈：前瞻角同向（或足够大海侧前瞻）时提前吃进大曲率，防凸湾滞后冲浅海。
    // 侧滑模式下若视野海面已低于目标带且前方非水墙，禁止向陆侧前馈把海面甩出视野。
    double feedforward = 0.0;
    const double pb = in.preview_bearing_deg;
    const bool preview_same_sign = (pb * raw_b > 0.0);
    const bool preview_seaward = (pb * sea_sign > 0.0);
    const bool suppress_inland_ff =
        cfg_.collider_slide_mode && (sea_sign != 0.0) && (pb * sea_sign < 0.0) &&
        (in.ocean_ratio >= 0.0) && (in.ocean_ratio < cfg_.ocean_ratio_min_target) &&
        (in.ahead_corridor_water_ratio < 0.38);
    if (!suppress_inland_ff &&
        (preview_same_sign || (preview_seaward && std::abs(pb) >= cfg_.preview_ff_min_abs_deg))) {
        feedforward = clampd(pb * cfg_.preview_ff_gain, -cfg_.preview_ff_max_deg, cfg_.preview_ff_max_deg);
    }

    // 前方走廊水体偏高：额外向陆温和纠偏，防直冲深水/浅海凹湾。
    double corridor_bias = 0.0;
    if (in.ahead_corridor_water_ratio >= cfg_.corridor_water_threshold && sea_sign != 0.0) {
        corridor_bias = -clampd((in.ahead_corridor_water_ratio - cfg_.corridor_water_threshold + 0.04) *
                                    cfg_.corridor_inland_gain,
                                0.0, cfg_.corridor_inland_max_deg) *
                        sea_sign;
    }

    const double eff_err = clampd(sm + dist_bias + ocean_area_bias + feedforward + corridor_bias,
                                  -cfg_.eff_yaw_err_clamp_deg, cfg_.eff_yaw_err_clamp_deg);

    // 比例系数平滑标定：反向过零/正在收敛降增益防过冲，同向持续弯道抬增益减滞后。
    const bool converging = prev_dx_px_.has_value() && last_out_.effective_yaw_err_deg * eff_err < 0.0;
    double kp = cfg_.kp_cruise_px_per_deg;
    if (converging) {
        kp = cfg_.kp_converge_px_per_deg;
    } else if (std::abs(eff_err) >= 18.0 && eff_err * sm > 0.0) {
        kp = cfg_.kp_curve_px_per_deg;
    }
    out.kp_used = kp;

    // 死区渐衰减归零（二次膝形），替代硬截断后骤跳。
    double target_dx = 0.0;
    if (std::abs(eff_err) <= cfg_.deadband_deg) {
        const double knee = (cfg_.deadband_deg > 0.0) ? (std::abs(eff_err) / cfg_.deadband_deg) : 1.0;
        target_dx = kp * eff_err * knee * knee;
    } else {
        target_dx = kp * eff_err;
    }

    // 单拍上限 + 步间变化率限幅（Slew-Rate Limiter）：彻底消除画面阶跃顿挫。
    const double step_cap = urgent ? cfg_.max_step_urgent_px : cfg_.max_step_px;
    target_dx = clampd(target_dx, -step_cap, step_cap);
    double dx = target_dx;
    if (prev_dx_px_.has_value()) {
        const double delta_cap = urgent ? cfg_.max_delta_urgent_px : cfg_.max_delta_px;
        const double delta = clampd(target_dx - *prev_dx_px_, -delta_cap, delta_cap);
        dx = *prev_dx_px_ + delta;
    }
    dx = clampd(dx, -step_cap, step_cap);

    // 侧滑模式视野保海硬限幅：海面占比低于目标带时严格限制向陆甩镜，杜绝单拍大甩把海面甩出视野导致丢海；
    // 即使海面充足（oc >= 30%），只要前方非高占比水墙（aw < 45%）也将单拍向陆甩镜限在 <=40px 防一拍甩丢海。
    if (cfg_.collider_slide_mode && sea_sign != 0.0 && in.ocean_ratio >= 0.0 && (dx * sea_sign < 0.0)) {
        double inland_cap = step_cap;
        if (in.ahead_corridor_water_ratio < 0.38) {
            if (in.ocean_ratio < cfg_.ocean_guard_low_ratio) {
                inland_cap = std::min(inland_cap, cfg_.ocean_guard_hard_inland_px);
            } else if (in.ocean_ratio < cfg_.ocean_ratio_min_target) {
                inland_cap = std::min(inland_cap, cfg_.ocean_guard_soft_inland_px);
            } else {
                inland_cap = std::min(inland_cap, 40.0);
            }
        } else if (in.ocean_ratio < cfg_.ocean_guard_low_ratio) {
            inland_cap = std::min(inland_cap, 30.0);
        } else if (in.ahead_corridor_water_ratio < 0.45) {
            inland_cap = std::min(inland_cap, 44.0);
        }
        dx = clampd(dx, -inland_cap, inland_cap);
    }
    // 侧滑模式低海面占比主动向海托底：当海面占比 < 32% 且前方走廊非水墙、非木码头预警时，
    // 禁止被大角向陆 bearing 抵消成 yaw=0px 停滞，保证每拍至少施加向海最小回拉偏航，稳稳落进 30%~46% 目标带。
    if (cfg_.collider_slide_mode && sea_sign != 0.0 && !in.pier_early_warning &&
        in.ocean_ratio >= 0.0 && in.ocean_ratio < 0.32 &&
        in.ahead_corridor_water_ratio < 0.28) {
        const double min_sea_dx = clampd((0.32 - in.ocean_ratio) * 220.0, 16.0, 56.0);
        if (dx * sea_sign < min_sea_dx) {
            dx = sea_sign * min_sea_dx;
        }
    }

    // 连续镜头指保活：|dx| 小于阈值只累计，连续 6 拍确实无需转向才允许抬指。
    if (std::abs(dx) < cfg_.keep_dx_threshold_px) {
        ++held_streak_;
    } else {
        held_streak_ = 0;
    }
    out.keep_camera_held = held_streak_ < cfg_.hold_keep_ticks;
    out.hold_release = !out.keep_camera_held;

    // 左摇杆前向解耦：
    // - 侧滑模式：左摇杆全程满顶接近正上方，仅做 ±3°..±8° 微调——离海稍远/海面偏少时轻靠水线侧滑，
    //   正前方水体偏高快怼墙时微向陆切顺，绝不因脚下踩水往陆地猛掰。
    // - 经典模式：保持原有安全直通与踩水避让。
    out.safety_pass_through =
        cfg_.collider_slide_mode
            ? (in.pier_first_tick_evade || in.deep_bay_inland_carve)
            : (in.pier_first_tick_evade || in.deep_bay_inland_carve ||
               (in.feet_water_ratio >= cfg_.extreme_feet_water_ratio) ||
               (in.eff_water_dist_px > 0.0 && in.eff_water_dist_px < cfg_.extreme_water_dist_px));
    double walk = kForwardWalkRad;
    if (out.safety_pass_through) {
        walk = in.safe_walk_angle_rad;
    } else if (cfg_.collider_slide_mode) {
        if (!near_obstacle && sea_sign != 0.0) {
            if (in.ahead_corridor_water_ratio >= cfg_.slide_corridor_relief_thr) {
                // 正前方水墙逼近：只做微向陆顺开（<= 8°），主要转向交由右手镜头切顺，彻底消灭怼墙掉速。
                const double relief_rad = clampd(
                    0.06 + (in.ahead_corridor_water_ratio - cfg_.slide_corridor_relief_thr) * 0.35,
                    0.06, cfg_.slide_inland_relief_max_rad);
                walk = kForwardWalkRad - sea_sign * relief_rad;
            } else {
                const bool need_sea_graze =
                    (in.eff_water_dist_px > cfg_.slide_target_dist_px) ||
                    (in.ocean_ratio >= 0.0 && in.ocean_ratio < cfg_.ocean_ratio_min_target);
                if (need_sea_graze) {
                    const double dist_term =
                        std::max(0.0, in.eff_water_dist_px - cfg_.slide_target_dist_px) * 0.0012;
                    const double oc_term =
                        (in.ocean_ratio >= 0.0 && in.ocean_ratio < cfg_.ocean_ratio_min_target)
                            ? ((cfg_.ocean_ratio_min_target - in.ocean_ratio) * 0.35)
                            : 0.0;
                    const double graze_rad =
                        clampd(0.05 + std::max(dist_term, oc_term), 0.05, cfg_.slide_grazing_max_rad);
                    walk = kForwardWalkRad + sea_sign * graze_rad;
                }
            }
        }
    } else if (water_too_close && sea_sign != 0.0) {
        const double inland_sign = -sea_sign;
        const double shortage = std::max(0.0, cfg_.min_safe_dist_px - in.eff_water_dist_px);
        const double assist_deg = clampd(cfg_.walk_assist_min_deg + shortage * 0.06 +
                                             std::max(0.0, in.feet_water_ratio - cfg_.feet_water_safe) * 30.0,
                                         cfg_.walk_assist_min_deg, 18.0);
        const bool feet_in_water = in.feet_water_ratio >= cfg_.feet_water_safe;
        const double assist_cap = feet_in_water ? cfg_.walk_water_escape_rad : cfg_.walk_clamp_rad;
        const double assist_rad = clampd(deg_to_rad(std::min(assist_deg, 18.0)), 0.0, assist_cap);
        walk = kForwardWalkRad + inland_sign * assist_rad;
    }
    out.walk_angle_rad = walk;

    out.effective_yaw_err_deg = eff_err;
    out.smoothed_bearing_deg = sm;
    out.dist_bias_deg = dist_bias;
    out.ocean_area_bias_deg = ocean_area_bias;
    out.feedforward_deg = feedforward;
    out.yaw_dx_px = dx;
    out.urgent = urgent;

    prev_dx_px_ = dx;
    last_out_ = out;
    return out;
}

bool should_recheck_false_lost_sea(const FalseLostSeaRecheckInput& in) noexcept {
    // 明显高占比草/雪内陆时抬头也见不到海，直接省掉 0.12s 复核；浅滩绿海则必须复核。
    return in.inland_grass_ratio < 0.35 && in.inland_snow_ratio < 0.30;
}

bool false_lost_sea_confirmed_sea(const FalseLostSeaRecheckInput& in) noexcept {
    return in.raw_deep_ocean_ratio >= 0.025 || in.ocean_ratio >= 0.04 || in.on_tidal_flat ||
           in.horizon_ocean_ratio >= 0.04;
}

bool FalseLostSeaConfirmGate::note(bool still_no_sea) noexcept {
    if (!still_no_sea) {
        streak = 0;
        return false;
    }
    if (streak < confirm_ticks) ++streak;
    return streak >= confirm_ticks;
}

BeachGuardGateOutput evaluate_beach_guard_gate(const BeachGuardGateConfig& cfg,
                                               const BeachGuardGateInput& in) noexcept {
    BeachGuardGateOutput out{};
    // 中度偏离 127~158px 属正常宽滩误差，交由平滑偏航拉回，不再触发沙滩守护急停；
    // 仅干沙滩邻接浅滩场景才启用 shoal_far_drift，且巨石压迫绝不直接触发沙滩守护误回切。
    out.shoal_far_drift = in.dry_sand_beside_shoal && (in.guard_ocean_dist_px > cfg.shoal_far_drift_px);
    out.hard_inland_risk = in.inland_boundary_risk && in.guard_ocean_dist_px > cfg.hard_inland_risk_px &&
                           (in.inland_grass_ratio >= cfg.inland_grass_min_ratio ||
                            in.inland_snow_ratio >= cfg.inland_snow_min_ratio);
    const double loss_px = in.contour_bump_boost_active ? cfg.deep_shore_loss_bump_px : cfg.deep_shore_loss_px;
    out.deep_shore_loss = (in.guard_ocean_dist_px > loss_px) ||
                          (in.guard_ocean_dist_px > cfg.deep_shore_loss_low_ocean_px &&
                           in.ocean_ratio < cfg.deep_shore_loss_low_ocean_ratio);
    out.trigger = out.shoal_far_drift || out.hard_inland_risk || out.deep_shore_loss;
    return out;
}

bool beach_guard_deadlock_ready(const BeachGuardGateConfig& cfg,
                                double since_last_guard_s,
                                std::size_t history_size,
                                bool same_spot_revisit,
                                bool progress_since_last_guard) noexcept {
    // 真死锁才允许抢跑冷却：足够久 + 足够历史 + 确实同点且无前进进展。
    return since_last_guard_s >= cfg.deadlock_recheck_min_s && history_size >= cfg.deadlock_history_min &&
           same_spot_revisit && !progress_since_last_guard;
}

bool post_pier_return_has_water_sign(bool on_tidal_flat,
                                    double tidal_ratio,
                                    double feet_water_ratio,
                                    double ahead_corridor_water_ratio) noexcept {
    return on_tidal_flat || tidal_ratio >= 0.06 || feet_water_ratio >= 0.10 ||
           ahead_corridor_water_ratio >= 0.12;
}

bool CruiseFailGuard::note(bool ok) noexcept {
    if (ok) {
        consecutive_fails = 0;
        exhausted = false;
        return false;
    }
    if (consecutive_fails < cfg.fail_grace_ticks) ++consecutive_fails;
    exhausted = consecutive_fails >= cfg.fail_grace_ticks;
    return exhausted;
}

bool should_reseat_idle_joystick(double hold_age_s, bool joy_vis_idle, bool vis_sprinting_now) noexcept {
    // 与 stall_grace_until 解耦：持指满 0.25s 且确未疾跑才判定空圈，避免疾跑帧误判。
    return joy_vis_idle && hold_age_s >= 0.25 && !vis_sprinting_now;
}

bool should_skip_stall_turn_after_reseat_fail(int reseat_attempts, bool recalibrated_ok) noexcept {
    return reseat_attempts >= 2 && recalibrated_ok;
}

InlandEscapeDecision compute_inland_away_walk_angle(double inland_ratio,
                                                    double inland_dx,
                                                    double inland_dy,
                                                    double open_ratio,
                                                    double open_dx,
                                                    double open_dy,
                                                    double fallback_angle_rad,
                                                    OceanSide last_known_side) noexcept {
    InlandEscapeDecision out{};
    out.walk_angle_rad = fallback_angle_rad;

    const double inland_mag = std::hypot(inland_dx, inland_dy);
    const double open_mag = std::hypot(open_dx, open_dy);
    const bool has_inland_vec = (inland_ratio >= 0.08) && (inland_mag >= 0.05);
    const bool has_open_vec = (open_ratio >= 0.06) && (open_mag >= 0.05);
    const double sea_x = seaward_sign(last_known_side);
    const bool has_sea_hint = (sea_x != 0.0);

    if (has_inland_vec) {
        double vx = -inland_dx / inland_mag;
        double vy = -inland_dy / inland_mag;
        out.used_inland_opposite = true;
        if (has_open_vec) {
            const double ox = open_dx / open_mag;
            const double oy = open_dy / open_mag;
            // 若已知海侧，仅当开阔区质心不明显背离海侧时才混入，避免草地旁的土路/围栏把逃离向量吸向内陆。
            if (!has_sea_hint || (ox * sea_x >= -0.15)) {
                const double bx = 0.70 * vx + 0.30 * ox;
                const double by = 0.70 * vy + 0.30 * oy;
                if (std::hypot(bx, by) >= 0.25) {
                    vx = bx;
                    vy = by;
                    out.used_open_centroid = true;
                }
            }
        }
        if (has_sea_hint) {
            const double norm = std::hypot(vx, vy);
            if (norm > 1e-6) {
                vx /= norm;
                vy /= norm;
            }
            // 叠加已知海侧牵引，确保逃离草地/雪地时稳定切回海岸而非沿内陆道路/围栏横穿。
            vx = 0.55 * vx + 0.45 * sea_x;
            vy = 0.55 * vy;
            if (vx * sea_x < 0.20) {
                vx = sea_x * 0.45;
            }
            out.used_seaward_bias = true;
        }
        out.walk_angle_rad = std::atan2(vy, vx);
        out.valid = true;
        return out;
    }

    if (has_open_vec) {
        double vx = open_dx / open_mag;
        double vy = open_dy / open_mag;
        out.used_open_centroid = true;
        if (has_sea_hint) {
            if (vx * sea_x < 0.0) {
                vx = sea_x;
                vy = 0.0;
            } else {
                vx = 0.35 * vx + 0.65 * sea_x;
                vy = 0.35 * vy;
            }
            out.used_seaward_bias = true;
        }
        out.walk_angle_rad = std::atan2(vy, vx);
        out.valid = true;
        return out;
    }

    if (has_sea_hint) {
        out.walk_angle_rad = std::atan2(0.0, sea_x);
        out.used_seaward_bias = true;
        out.valid = true;
        return out;
    }

    return out;
}

double TopDownPitchGuard::compute_return_press_px(double lift_px, double base_press_px, double now_s) noexcept {
    const double lift = std::max(0.0, lift_px);
    const double base_press = std::clamp(base_press_px, 0.0, lift);
    const double cap = std::max(0.0, max_net_lift_px);
    const double projected_net = net_lift_px + (lift - base_press);
    double actual_press = base_press;
    if (projected_net > cap) {
        actual_press = std::min(lift, base_press + (projected_net - cap));
    }
    net_lift_px = std::clamp(net_lift_px + (lift - actual_press), 0.0, cap);
    if (net_lift_px > 0.5) {
        last_lift_t = now_s;
    }
    return actual_press;
}

double TopDownPitchGuard::poll_periodic_relock_px(double now_s, bool camera_held, bool in_cruise) noexcept {
    if (!in_cruise || camera_held || net_lift_px <= 0.5) {
        return 0.0;
    }
    if ((now_s - last_lift_t) < std::max(1.0, relock_interval_s)) {
        return 0.0;
    }
    const double press = net_lift_px;
    net_lift_px = 0.0;
    last_lift_t = now_s;
    return press;
}

void PureYawEdgePDController::reset() noexcept {
    prev_side_ = OceanSide::None;
    initialized_ = false;
    ema_deep_oc_ = 0.0;
    ema_aw_ = 0.0;
    prev_bearing_deg_ = 0.0;
    prev_yaw_dx_ = 0.0;
}

PureYawEdgePDOutput PureYawEdgePDController::step(const PureYawEdgePDInput& in) noexcept {
    PureYawEdgePDOutput out{};
    if (in.ocean_side == OceanSide::None) {
        reset();
        return out;
    }
    if (prev_side_ != in.ocean_side) {
        reset();
        prev_side_ = in.ocean_side;
    }

    const double sea_sign = (in.ocean_side == OceanSide::Left) ? -1.0 : 1.0;
    const double dt_s = std::clamp(in.dt_s, 0.04, 0.50);
    const double raw_deep = std::clamp(in.raw_deep_ocean_ratio, 0.0, 1.0);
    const double raw_aw = std::clamp(in.raw_ahead_water_ratio, 0.0, 1.0);

    if (!initialized_ || dt_s >= 0.35) {
        ema_deep_oc_ = raw_deep;
        ema_aw_ = raw_aw;
        prev_bearing_deg_ = 0.0;
        prev_yaw_dx_ = 0.0;
    } else {
        ema_deep_oc_ = 0.55 * raw_deep + 0.45 * ema_deep_oc_;
        ema_aw_ = 0.60 * raw_aw + 0.40 * ema_aw_;
    }

    const double b_raw = std::clamp(in.contour_bearing_deg, -135.0, 135.0);
    const double pb = std::clamp(in.preview_bearing_deg, -135.0, 135.0);
    double b = b_raw;
    // R140 预瞄入弯：深海占屏充足 (>=30%) 且远距预瞄发现前方 90° 内弯 (pb 向陆 >=38°) 且近距已起弯/前方见水时，
    // 提前按 0.72*pb 平滑左/右切顺，复刻实操视频提前 1~1.5s 顺弯不撞深海墙。
    const bool preview_sharp_inland =
        (raw_deep >= 0.30) && (pb * sea_sign <= -38.0) &&
        ((b_raw * sea_sign <= -8.0) || (raw_aw >= 0.25));
    if (preview_sharp_inland) {
        const double preview_b = pb * 0.72;
        if (preview_b * sea_sign < b * sea_sign) {
            b = preview_b;
        }
    }
    const double prev_b = prev_bearing_deg_;
    const bool has_real_deep_sea = (raw_deep >= 0.26);
    // R139/R140/R141：角色常态踩在白浪/浅水缘上行走，仅正前方真深海前墙 (raw_aw >= 0.40) 或深踩水且前方有水才触发向陆兜底；
    // 干沙外漂 (drifting_onto_sand) 仅在真正干沙滩 (tidal < 0.12) 且等高线未要求向陆过弯 (b*sea_sign >= -8°) 时触发；
    // 草/雪护栏 (grass_guard) 严禁在深海充裕 (>=28%) 或正前方有水墙 (>=25%) 时误触发，
    // 否则窄滩边草角 (grass=5~8%, deep=48~54%, aw=70%) 会把角色反手按进深海空气墙死锁！
    const bool ahead_deep_wall =
        has_real_deep_sea && (raw_aw >= 0.40 || (in.feet_water_ratio >= 0.42 && raw_aw >= 0.24));
    const bool grass_guard =
        !ahead_deep_wall &&
        (raw_aw < 0.22) &&
        ((in.inland_grass_ratio >= 0.10 && raw_deep < 0.38) ||
         (in.inland_grass_ratio >= 0.06 && raw_deep < 0.26) ||
         (in.inland_snow_ratio >= 0.14 && raw_deep < 0.35));
    const bool ocean_slipping_away =
        !ahead_deep_wall && (raw_deep < 0.20) && (raw_aw < 0.18) && (in.feet_water_ratio < 0.12);
    const bool on_dry_sand = (in.tidal_ratio < 0.12);
    const bool drifting_onto_sand =
        !ahead_deep_wall && on_dry_sand && (in.ctrl_ocean_dist_px > 75.0) &&
        (raw_aw < 0.20) && (in.feet_water_ratio < 0.10) && (b * sea_sign >= -8.0);

    double target_yaw = 0.0;
    bool urgent = false;

    if (grass_guard) {
        // 安全兜底 1：见草/雪严禁向陆转镜，果断向海拉回。
        urgent = true;
        const double grass_mag = std::clamp(
            24.0 + std::max(0.0, in.inland_grass_ratio - 0.04) * 70.0 +
                std::max(0.0, in.inland_snow_ratio - 0.10) * 50.0,
            24.0, 46.0);
        const double b_sea = (b * sea_sign > 0.0) ? std::abs(b) * 1.25 : 0.0;
        target_yaw = sea_sign * std::clamp(std::max(grass_mag, b_sea), 24.0, 48.0);
    } else if (ahead_deep_wall && (b * sea_sign >= -16.0)) {
        // 安全兜底 2：90° 深海直角前墙且等高线角未及时转向陆侧 -> 平滑向陆滑出直角（cap 34px）。
        urgent = true;
        const double aw_eff = std::max(ema_aw_, raw_aw);
        const double wall_mag = std::clamp(
            20.0 + std::max(0.0, aw_eff - 0.40) * 38.0 + std::max(0.0, in.feet_water_ratio - 0.35) * 20.0,
            20.0, 34.0);
        target_yaw = -sea_sign * wall_mag;
    } else if (ocean_slipping_away) {
        // 安全兜底 3：真实深海占比已跌破 20% 且前方无水，果断向海拉回保持深海占屏。
        urgent = true;
        const double b_sea = (b * sea_sign > 0.0) ? std::abs(b) * 1.15 : 0.0;
        target_yaw = sea_sign * std::clamp(std::max(22.0, b_sea), 22.0, 44.0);
    } else if (std::abs(b) <= cfg_.bearing_deadband_deg &&
               in.dist_to_lane_px <= cfg_.lane_comfort_hi_px &&
               !drifting_onto_sand &&
               raw_aw < 0.34) {
        // 直道 / 缓弯贴边舒适带：严格 0 滑屏！释放右手触点，自然贴着海边滑行，零 S 形。
        target_yaw = 0.0;
    } else if (std::abs(b) > cfg_.sharp_bend_deg) {
        // 急弯 / 90° 拐角档：向海果断跟弯 (cap 48px)，向陆足够转出直角又不甩丢海面 (cap 34px)。
        urgent = true;
        const bool turning_seaward = (b * sea_sign > 0.0);
        const double gain = turning_seaward ? 1.45 : 0.72;
        const double cap = turning_seaward ? 48.0 : 34.0;
        target_yaw = std::clamp(b * gain, -cap, cap);
    } else {
        // 复刻 MaaPetit 原版 _contour_2d_steer_step 三档比例律（向海果断贴浪，向陆平滑过弯 14/18/26px）
        const bool turning_seaward = (b * sea_sign > 0.0);
        double gain = turning_seaward ? 0.95 : 0.48;
        double cap = turning_seaward ? 34.0 : 18.0;
        if (initialized_ && (prev_b * b < 0.0) && std::abs(prev_b) < 35.0) {
            gain = turning_seaward ? 0.65 : 0.34;
            cap = turning_seaward ? 24.0 : 14.0;
        } else if (initialized_ && std::abs(b) >= 16.0 && (prev_b * b > 0.0)) {
            gain = turning_seaward ? 1.30 : 0.65;
            cap = turning_seaward ? 44.0 : 26.0;
            urgent = true;
        }
        target_yaw = std::clamp(b * gain, -cap, cap);
    }

    // 干沙外漂主动回拉：仅真正干沙滩离水 > 75px 且无需向陆过弯时向海拉回，死守白浪缘绝不上草地。
    if (drifting_onto_sand && !grass_guard) {
        const double dist_pull = std::clamp(16.0 + (in.ctrl_ocean_dist_px - 75.0) * 0.25, 16.0, 44.0);
        if (target_yaw * sea_sign < dist_pull) {
            target_yaw = sea_sign * dist_pull;
            urgent = true;
        }
    }

    // 保海硬天花板（R140）：仅按真实深海屏占比 (<28%) 门控，绝不再拿浅滩 dist>68px 卡死 90° 内弯！
    // 深海仍占 >=28% 时允许等高线平滑转出 90° 弯角；一旦深海缩到 <28% 且前方无水墙 (<30%) 立即停止向陆，绝不甩上干沙滩。
    if (!ahead_deep_wall &&
        (raw_deep < 0.28 || (on_dry_sand && in.ctrl_ocean_dist_px > 95.0)) &&
        raw_aw < 0.30 &&
        (target_yaw * sea_sign < 0.0)) {
        target_yaw = 0.0;
    }

    // 进入舒适带直接归零释放右手；过弯时轻度滤波防毛刺，反向时清零旧惯性。
    double cmd = 0.0;
    if (std::abs(target_yaw) < cfg_.deadband_px) {
        prev_yaw_dx_ = 0.0;
        cmd = 0.0;
    } else {
        if (target_yaw * prev_yaw_dx_ < 0.0) {
            prev_yaw_dx_ = 0.0;
        }
        const double alpha = urgent ? 0.72 : 0.58;
        cmd = alpha * target_yaw + (1.0 - alpha) * prev_yaw_dx_;
        prev_yaw_dx_ = cmd;
        if (std::abs(cmd) < cfg_.deadband_px) {
            cmd = 0.0;
        }
    }

    prev_bearing_deg_ = b;
    initialized_ = true;

    out.yaw_dx_px = cmd;
    out.composite_err_px = b;
    out.d_term_px = 0.0;
    out.ema_deep_oc = ema_deep_oc_;
    out.ema_aw = ema_aw_;
    out.urgent = urgent;
    return out;
}

} // namespace petit::coastal
