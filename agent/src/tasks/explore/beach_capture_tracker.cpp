#include "petit/explore/beach_capture_tracker.hpp"

#include <algorithm>
#include <cmath>

namespace petit::explore {

namespace {

constexpr double kPi = 3.14159265358979323846;

double to_720_x(double x, int frame_w) noexcept {
    return x * (1280.0 / static_cast<double>(std::max(1, frame_w)));
}

double to_720_y(double y, int frame_h) noexcept {
    return y * (720.0 / static_cast<double>(std::max(1, frame_h)));
}

} // namespace

double resolve_beach_lead_time_s(int class_id, const BeachCaptureTrackerConfig& cfg) noexcept {
    if (is_beach_fleeing_small(class_id)) {
        return std::clamp(cfg.lead_fleeing_small_s, 0.0, 0.80);
    }
    if (is_beach_langoustine(class_id) || is_beach_clawed_lobster(class_id)) {
        return std::clamp(cfg.lead_lobster_s, 0.0, 0.60);
    }
    return std::clamp(cfg.lead_stationary_s, 0.0, 0.30);
}

ReefRockAvoidance compute_reef_rock_avoidance(const std::vector<BeachDetection>& reef_rocks,
                                              int frame_w,
                                              int frame_h,
                                              OceanSide ocean_side) noexcept {
    ReefRockAvoidance out{};
    if (frame_w <= 0 || frame_h <= 0 || reef_rocks.empty()) {
        return out;
    }
    const double sx = 1280.0 / static_cast<double>(frame_w);
    const double sy = 720.0 / static_cast<double>(frame_h);
    double best_score = -1.0;
    for (const auto& r : reef_rocks) {
        if (r.class_id != kBeachClassReefRock || r.confidence < 0.40f) continue;
        const double x1 = r.x1 * sx;
        const double x2 = r.x2 * sx;
        const double y1 = r.y1 * sy;
        const double y2 = r.y2 * sy;
        const double w = x2 - x1;
        const double h = y2 - y1;
        const double cx = 0.5 * (x1 + x2);
        const double cy = 0.5 * (y1 + y2);
        // 角色位于 (640, 418)：礁石侵入正前方近距走廊 [450..830] x [250..470] 且具有明显体量时触发滑绕。
        const bool overlaps_corridor =
            (x2 >= 520.0 && x1 <= 760.0 && y2 >= 275.0 && y1 <= 465.0 && w >= 72.0 && h >= 48.0);
        if (!overlaps_corridor) continue;
        const double closeness = (y2 - 250.0) + w * 0.5 - std::abs(cx - 640.0) * 0.6;
        if (closeness > best_score) {
            best_score = closeness;
            out.blocked = true;
            out.rock_cx_720 = cx;
            out.rock_cy_720 = cy;
            out.rock_w_720 = w;
        }
    }
    if (!out.blocked) {
        return out;
    }
    // 优先绕向礁石偏离更宽敞一侧；若正居中挡路，则优先向内陆安全侧滑绕（避免绕进深海）。
    bool go_right = (out.rock_cx_720 < 625.0);
    if (std::abs(out.rock_cx_720 - 640.0) <= 32.0 && ocean_side != OceanSide::None) {
        go_right = (ocean_side == OceanSide::Left);
    }
    out.walk_angle_rad = go_right ? (-0.22 * kPi) : (-0.78 * kPi);
    out.yaw_dx_px_720 = go_right ? 46.0 : -46.0;
    return out;
}

void BeachTargetTracker::reset() noexcept {
    active_.reset();
    skip_zones_.clear();
}

void BeachTargetTracker::notify_strike_executed(double now_s) noexcept {
    last_strike_s_ = now_s;
    active_.reset();
}

bool BeachTargetTracker::is_in_skip_zone(double x_720, double y_720, double now_s) const noexcept {
    const double r = std::max(10.0, cfg_.skip_zone_radius_px_720);
    for (const auto& z : skip_zones_) {
        if (now_s < z.until_s && std::hypot(x_720 - z.x_720, y_720 - z.y_720) <= r) {
            return true;
        }
    }
    return false;
}

bool BeachTargetTracker::is_target_deep_sea_safe(double x_720,
                                                 double y_720,
                                                 const CoastlineAnalysis& deep_coast,
                                                 OceanSide ocean_side,
                                                 bool in_shallow_wade,
                                                 const ImageView& pure_deep_mask_small) const noexcept {
    // 优先使用 2D 纯深海像素掩膜精判目标所在位置本身是否落入深海：
    // 彻底消除 R7b 中 1D 上半屏竖线 ahead_edge_x_720 在斜向浅滩下半屏误杀 57% 真实浅滩生物的问题。
    if (!pure_deep_mask_small.empty() && pure_deep_mask_small.channels() == 1) {
        const int mw = pure_deep_mask_small.width();
        const int mh = pure_deep_mask_small.height();
        const int mx = std::clamp(static_cast<int>(std::floor(x_720 * static_cast<double>(mw) / 1280.0)), 0, mw - 1);
        const int my = std::clamp(static_cast<int>(std::floor(y_720 * static_cast<double>(mh) / 720.0)), 0, mh - 1);
        const int rad = in_shallow_wade ? 1 : 2;
        int deep_cnt = 0;
        int total_cnt = 0;
        for (int yy = std::max(0, my - rad); yy <= std::min(mh - 1, my + rad); ++yy) {
            const std::uint8_t* row = pure_deep_mask_small.row(yy);
            for (int xx = std::max(0, mx - rad); xx <= std::min(mw - 1, mx + rad); ++xx) {
                ++total_cnt;
                if (row[xx] != 0) ++deep_cnt;
            }
        }
        // 目标周围超过 60% 为纯深海才拒追；位于宽浅滩/湿沙边缘的生物全额放行。
        return (total_cnt == 0) || (deep_cnt * 10 < total_cnt * 6);
    }
    if (!deep_coast.ahead_edge_x_720.has_value() || ocean_side == OceanSide::None) {
        return true;
    }
    const double margin_px = in_shallow_wade ? 10.0 : 24.0;
    if (ocean_side == OceanSide::Left) {
        return x_720 >= (*deep_coast.ahead_edge_x_720 + margin_px);
    }
    return x_720 <= (*deep_coast.ahead_edge_x_720 - margin_px);
}

bool BeachTargetTracker::is_eligible_target(const BeachDetection& det,
                                            int frame_w,
                                            int frame_h,
                                            const CoastlineAnalysis& deep_coast,
                                            OceanSide ocean_side,
                                            bool in_shallow_wade,
                                            bool shell_coral_pickup_enabled,
                                            double now_s,
                                            const ImageView& pure_deep_mask_small) const noexcept {
    if (det.has_warning() || is_beach_ignored_class(det.class_id) || det.class_id == kBeachClassReefRock) {
        return false;
    }
    if (det.class_id == kBeachClassShell && !shell_coral_pickup_enabled) {
        return false;
    }
    const double x_720 = to_720_x(det.cx(), frame_w);
    const double y_720 = to_720_y(det.cy(), frame_h);
    if (!is_target_deep_sea_safe(x_720, y_720, deep_coast, ocean_side, in_shallow_wade, pure_deep_mask_small)) {
        return false;
    }
    if (is_in_skip_zone(x_720, y_720, now_s)) {
        return false;
    }
    const double dist = std::hypot(x_720 - cfg_.player_x_720, y_720 - cfg_.player_y_720);
    return dist <= std::max(80.0, cfg_.max_chase_dist_px_720);
}

bool BeachTargetTracker::is_in_tongs_strike_zone(double x_720, double y_720) const noexcept {
    const double rx = std::max(12.0, cfg_.strike_radius_x_720);
    const double ry = std::max(12.0, cfg_.strike_radius_y_720);
    const double nx = (x_720 - cfg_.strike_center_x_720) / rx;
    const double ny = (y_720 - cfg_.strike_center_y_720) / ry;
    return (nx * nx + ny * ny) <= 1.0;
}

BeachChaseCommand BeachTargetTracker::update(double now_s,
                                             double dt_s,
                                             int frame_w,
                                             int frame_h,
                                             const std::vector<BeachDetection>& ranked_targets,
                                             const CoastlineAnalysis& deep_coast,
                                             OceanSide ocean_side,
                                             bool in_shallow_wade,
                                             bool shell_coral_pickup_enabled,
                                             bool enable_tongs,
                                             bool tongs_equipped,
                                             double applied_cam_dx_720,
                                             double applied_walk_angle_rad,
                                             double applied_walk_mag,
                                             const ImageView& pure_deep_mask_small) {
    BeachChaseCommand out{};
    if (frame_w <= 0 || frame_h <= 0) {
        return out;
    }

    const double safe_dt = std::clamp(dt_s, 0.03, 0.75);
    // 相机向右拖 (+dx) 会导致静止地面物体向左平移 (-dx * gain)；
    // 角色沿 (cos(angle), sin(angle)) 步行时，静止地面物体沿反方向产生屏幕光流，一并补偿以还原生物真实速度。
    const double cam_comp_x = -applied_cam_dx_720 * cfg_.cam_yaw_pixel_gain;
    const double walk_mag_clamped = std::clamp(applied_walk_mag, 0.0, 1.0);
    const double walk_comp_x = (walk_mag_clamped > 1e-3)
                                   ? (-std::cos(applied_walk_angle_rad) * walk_mag_clamped * cfg_.self_walk_speed_px_s * safe_dt)
                                   : 0.0;
    const double walk_comp_y = (walk_mag_clamped > 1e-3)
                                   ? (-std::sin(applied_walk_angle_rad) * walk_mag_clamped * cfg_.self_walk_speed_px_s * safe_dt)
                                   : 0.0;
    const double ego_comp_x = cam_comp_x + walk_comp_x;
    const double ego_comp_y = walk_comp_y;

    // 对跳过区同步施加转镜与步行运动补偿，并清理过期或移出屏外的旧跳过区，杜绝转向后误屏蔽新目标。
    for (auto& z : skip_zones_) {
        z.x_720 += ego_comp_x;
        z.y_720 += ego_comp_y;
    }
    skip_zones_.erase(
        std::remove_if(skip_zones_.begin(), skip_zones_.end(),
                       [now_s](const SkipZone& z) {
                           return now_s >= z.until_s ||
                                  z.x_720 < -160.0 || z.x_720 > 1440.0 ||
                                  z.y_720 < -160.0 || z.y_720 > 880.0;
                       }),
        skip_zones_.end());

    // 1. 尝试与既有活跃轨迹关联（优先精确同类 class_id，其次同价值层；门限上限钳位防低帧跨目标跳锁）。
    const BeachDetection* matched = nullptr;
    if (active_.has_value()) {
        const double pred_x = active_->x_720 + ego_comp_x + active_->vx_720_s * safe_dt;
        const double pred_y = active_->y_720 + ego_comp_y + active_->vy_720_s * safe_dt;
        const double gate = std::min(
            std::max(cfg_.match_base_radius_px_720, cfg_.max_match_gate_px_720),
            cfg_.match_base_radius_px_720 + cfg_.match_speed_pad_px_s * safe_dt);
        double best_same_cls_d = gate;
        const BeachDetection* same_cls_match = nullptr;
        double best_tier_d = gate;
        const BeachDetection* tier_match = nullptr;
        const BeachTargetTier active_tier = beach_target_tier(active_->class_id);
        for (const auto& det : ranked_targets) {
            if (!is_eligible_target(det, frame_w, frame_h, deep_coast, ocean_side, in_shallow_wade,
                                    shell_coral_pickup_enabled, now_s, pure_deep_mask_small)) {
                continue;
            }
            if (beach_target_tier(det.class_id) != active_tier) {
                continue;
            }
            const double dx = to_720_x(det.cx(), frame_w) - pred_x;
            const double dy = to_720_y(det.cy(), frame_h) - pred_y;
            const double d = std::hypot(dx, dy);
            if (det.class_id == active_->class_id) {
                if (d <= best_same_cls_d) {
                    best_same_cls_d = d;
                    same_cls_match = &det;
                }
            } else if (d <= best_tier_d) {
                best_tier_d = d;
                tier_match = &det;
            }
        }
        matched = (same_cls_match != nullptr) ? same_cls_match : tier_match;
    }

    if (matched != nullptr && active_.has_value()) {
        const double nx = to_720_x(matched->cx(), frame_w);
        const double ny = to_720_y(matched->cy(), frame_h);
        const double inst_vx = (nx - (active_->x_720 + ego_comp_x)) / safe_dt;
        const double inst_vy = (ny - (active_->y_720 + ego_comp_y)) / safe_dt;
        const double speed = std::hypot(inst_vx, inst_vy);
        const bool is_stationary_cls =
            (matched->class_id == kBeachClassSeaUrchin || matched->class_id == kBeachClassShell);
        const double max_spd = is_stationary_cls ? cfg_.max_stationary_speed_px_s : cfg_.max_valid_speed_px_s;
        if (speed <= max_spd) {
            const double alpha = std::clamp(cfg_.velocity_ema_alpha, 0.1, 0.9);
            if (active_->age_frames <= 1) {
                active_->vx_720_s = inst_vx;
                active_->vy_720_s = inst_vy;
            } else {
                active_->vx_720_s = alpha * inst_vx + (1.0 - alpha) * active_->vx_720_s;
                active_->vy_720_s = alpha * inst_vy + (1.0 - alpha) * active_->vy_720_s;
            }
        } else if (is_stationary_cls) {
            active_->vx_720_s *= 0.3;
            active_->vy_720_s *= 0.3;
        }
        active_->class_id = matched->class_id;
        active_->confidence = matched->confidence;
        active_->x_720 = nx;
        active_->y_720 = ny;
        active_->age_frames += 1;
        active_->miss_frames = 0;
        active_->last_seen_s = now_s;
        const double cur_dist = std::hypot(nx - cfg_.player_x_720, ny - cfg_.player_y_720);
        if (cur_dist + std::max(4.0, cfg_.chase_stall_min_progress_px_720) <= active_->best_dist_px_720) {
            active_->best_dist_px_720 = cur_dist;
            active_->last_progress_s = now_s;
            active_->stall_ticks_no_progress = 0;
        } else {
            active_->stall_ticks_no_progress += 1;
        }
    } else if (active_.has_value()) {
        // 短暂水花/波纹遮挡容忍 <= max_miss_frames 拍外推，避免刚追到面前就放弃目标。
        active_->miss_frames += 1;
        active_->stall_ticks_no_progress += 1;
        if (active_->miss_frames > std::max(0, cfg_.max_miss_frames)) {
            active_.reset();
        } else {
            active_->x_720 = std::clamp(active_->x_720 + ego_comp_x + active_->vx_720_s * safe_dt, 0.0, 1280.0);
            active_->y_720 = std::clamp(active_->y_720 + ego_comp_y + active_->vy_720_s * safe_dt, 0.0, 720.0);
            active_->vx_720_s *= 0.7;
            active_->vy_720_s *= 0.7;
        }
    }

    // 2. 无活跃轨迹时，从已按价值/近距排序的合法目标中起锁最高优目标。
    if (!active_.has_value()) {
        for (const auto& det : ranked_targets) {
            if (!is_eligible_target(det, frame_w, frame_h, deep_coast, ocean_side, in_shallow_wade,
                                    shell_coral_pickup_enabled, now_s, pure_deep_mask_small)) {
                continue;
            }
            BeachTrackedTarget tr{};
            tr.class_id = det.class_id;
            tr.confidence = det.confidence;
            tr.x_720 = to_720_x(det.cx(), frame_w);
            tr.y_720 = to_720_y(det.cy(), frame_h);
            tr.age_frames = 1;
            tr.miss_frames = 0;
            tr.first_seen_s = now_s;
            tr.last_seen_s = now_s;
            tr.best_dist_px_720 = std::hypot(tr.x_720 - cfg_.player_x_720, tr.y_720 - cfg_.player_y_720);
            tr.last_progress_s = now_s;
            tr.stall_ticks_no_progress = 0;
            active_ = tr;
            break;
        }
    }

    if (!active_.has_value()) {
        return out;
    }

    // 3. 单目标追击超时 + 卡障无进展早退保护（需同时满足时长与最少无进展帧数，避免低帧抖动误弃目标）。
    const double raw_player_dist =
        std::hypot(active_->x_720 - cfg_.player_x_720, active_->y_720 - cfg_.player_y_720);
    const bool chase_timed_out = (now_s - active_->first_seen_s) >= std::max(1.0, cfg_.max_chase_duration_s);
    const bool chase_stalled =
        cfg_.chase_stall_abort_s > 0.0 &&
        (now_s - active_->last_progress_s) >= cfg_.chase_stall_abort_s &&
        active_->stall_ticks_no_progress >= std::max(1, cfg_.chase_stall_min_ticks) &&
        raw_player_dist > std::max(60.0, cfg_.close_instant_strike_px_720);
    if (chase_timed_out || chase_stalled) {
        skip_zones_.push_back(SkipZone{active_->x_720, active_->y_720, now_s + std::max(1.0, cfg_.skip_cooldown_s)});
        active_.reset();
        out.timed_out_skipped = true;
        return out;
    }

    // 4. 计算预判截击点与赶海钳起手打击点。
    const double t_lead = resolve_beach_lead_time_s(active_->class_id, cfg_);
    double lead_dx = active_->vx_720_s * t_lead;
    double lead_dy = active_->vy_720_s * t_lead;
    const double lead_norm = std::hypot(lead_dx, lead_dy);
    if (lead_norm > cfg_.max_lead_px_720 && lead_norm > 1e-6) {
        const double scale = cfg_.max_lead_px_720 / lead_norm;
        lead_dx *= scale;
        lead_dy *= scale;
    }
    const double lead_x = std::clamp(active_->x_720 + lead_dx, 24.0, 1256.0);
    const double lead_y = std::clamp(active_->y_720 + lead_dy, 24.0, 696.0);

    const double strike_x = std::clamp(active_->x_720 + active_->vx_720_s * cfg_.tongs_windup_s, 0.0, 1280.0);
    const double strike_y = std::clamp(active_->y_720 + active_->vy_720_s * cfg_.tongs_windup_s, 0.0, 720.0);

    const double vec_x = lead_x - cfg_.player_x_720;
    const double vec_y = lead_y - cfg_.player_y_720;
    const double dist = std::hypot(vec_x, vec_y);

    out.active = true;
    out.class_id = active_->class_id;
    out.confidence = active_->confidence;
    out.track_age = active_->age_frames;
    out.is_shell_ground_pickup = (active_->class_id == kBeachClassShell);
    out.raw_x_720 = active_->x_720;
    out.raw_y_720 = active_->y_720;
    out.lead_x_720 = lead_x;
    out.lead_y_720 = lead_y;
    out.strike_x_720 = strike_x;
    out.strike_y_720 = strike_y;
    out.vx_720_s = active_->vx_720_s;
    out.vy_720_s = active_->vy_720_s;
    out.dist_px_720 = dist;

    // 360° 截击摇杆方向（screen_y 向下为正，与 VirtualJoystick 极角一致：-pi/2=正前上，0=正右，pi=正左）。
    if (dist > 6.0) {
        out.walk_angle_rad = std::atan2(vec_y, vec_x);
        out.walk_mag = (dist < 85.0) ? 0.72 : 1.0;
    } else {
        out.walk_angle_rad = -0.5 * kPi;
        out.walk_mag = 0.45;
    }
    // 同步轻转镜头使预判点落在角色正前方（便于赶海钳挥击方向与视野居中）。
    out.yaw_dx_px_720 = std::clamp(vec_x * 0.24, -56.0, 56.0);

    // 5. 预判出钳门控：
    // - 静止海胆（class 3）不惊逃，直接走近等黄标 100% 稳捕，避免预判侧偏空挥白耗 1.2s；
    // - 常规：非贝壳/非静止海胆移动生物、连续跟踪 >= min_strike_track_age、未丢检且预测落入打击椭圆；
    // - 贴身抢钳：高置信逃逸小海鲜（0..2）已贴身落于内圈 <= close_instant_strike_px_720 时，允许第 1 帧即时抢钳防惊逃！
    const bool cooldown_ok = (now_s - last_strike_s_) >= std::max(0.25, cfg_.min_strike_cooldown_s);
    const double raw_strike_dist = std::hypot(active_->x_720 - cfg_.strike_center_x_720,
                                              active_->y_720 - cfg_.strike_center_y_720);
    const bool close_instant_ok =
        is_beach_fleeing_small(active_->class_id) &&
        active_->confidence >= cfg_.close_instant_strike_min_conf &&
        raw_strike_dist <= std::max(0.0, cfg_.close_instant_strike_px_720);
    const bool age_ok = (active_->age_frames >= std::max(1, cfg_.min_strike_track_age)) || close_instant_ok;
    const bool stationary_sea_urchin = (active_->class_id == kBeachClassSeaUrchin);
    if (enable_tongs && tongs_equipped && !out.is_shell_ground_pickup && !stationary_sea_urchin &&
        cooldown_ok && active_->miss_frames == 0 && age_ok &&
        is_in_tongs_strike_zone(strike_x, strike_y)) {
        out.should_predictive_strike = true;
    }
    return out;
}

bool should_sprint_during_beach_chase(const BeachChaseCommand& chase,
                                      bool auto_sprint_enabled,
                                      bool multitouch_available,
                                      double deep_ahead_water_ratio,
                                      double deep_feet_water_ratio,
                                      double pier_ahead_ratio,
                                      bool has_near_warning,
                                      bool out_of_zone) noexcept {
    if (!auto_sprint_enabled || !multitouch_available) return false;
    if (!chase.active || chase.should_predictive_strike || chase.is_shell_ground_pickup) return false;
    if (has_near_warning || out_of_zone) return false;
    // 静止海胆近距（<245px）步行即可稳抓且避免疾跑惯性冲过头；逃逸类虾/蟹/海螯虾 >=175px 即刻疾跑贴近。
    const double min_sprint_dist = (chase.class_id == kBeachClassSeaUrchin) ? 245.0 : 175.0;
    if (chase.dist_px_720 < min_sprint_dist || chase.walk_mag < 0.85) return false;
    if (std::abs(chase.yaw_dx_px_720) > 44.0) return false;
    if (deep_ahead_water_ratio >= 0.25 || deep_feet_water_ratio >= 0.14 || pier_ahead_ratio >= 0.12) {
        return false;
    }
    return true;
}

} // namespace petit::explore
