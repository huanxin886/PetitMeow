#include "petit/fish_tracker.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>

namespace petit {

std::pair<double, double> TrackedFish::predict_at(double dt_s, double scale) const noexcept {
    const double s = std::max(0.25, scale);
    const double dt = std::clamp(dt_s, 0.0, 0.80);
    if (dt <= 1e-5) {
        return {x, y};
    }
    double dx = vx * dt;
    double dy = vy * dt;
    const double max_shift = 90.0 * s;
    const double mag = std::hypot(dx, dy);
    if (mag > max_shift) {
        dx *= (max_shift / mag);
        dy *= (max_shift / mag);
    }
    return {x + dx, y + dy};
}

void FishShadowTracker::KalmanAxis1D::init(double p, double s) {
    pos = p;
    vel = 0.0;
    const double p_std = 10.0 * s;
    const double v_std = 120.0 * s;
    p00 = p_std * p_std;
    p01 = 0.0;
    p11 = v_std * v_std;
}

void FishShadowTracker::KalmanAxis1D::predict(double dt, double sigma_a_px) {
    if (dt <= 1e-6) {
        return;
    }
    pos += vel * dt;
    const double dt2 = dt * dt;
    const double dt3 = dt2 * dt;
    const double dt4 = dt2 * dt2;
    const double q = sigma_a_px * sigma_a_px;
    const double q00 = 0.25 * dt4 * q;
    const double q01 = 0.50 * dt3 * q;
    const double q11 = dt2 * q;

    const double np00 = p00 + 2.0 * dt * p01 + dt2 * p11 + q00;
    const double np01 = p01 + dt * p11 + q01;
    const double np11 = p11 + q11;
    p00 = np00;
    p01 = np01;
    p11 = np11;
}

void FishShadowTracker::KalmanAxis1D::boost_velocity_cov(double s) {
    const double v_std = 95.0 * s;
    p11 = std::max(p11, v_std * v_std);
    p01 *= 0.25;
}

void FishShadowTracker::KalmanAxis1D::update(double meas, double meas_var) {
    const double r = std::max(1.0, meas_var);
    const double innov = meas - pos;
    const double s_var = std::max(1e-6, p00 + r);
    const double k0 = p00 / s_var;
    const double k1 = p01 / s_var;

    pos += k0 * innov;
    vel += k1 * innov;

    // Joseph 形式对称正定协方差更新，防止长时间运行数值漂移为负方差。
    const double one_m_k0 = 1.0 - k0;
    const double np00 = one_m_k0 * one_m_k0 * p00 + k0 * k0 * r;
    const double np01 = one_m_k0 * (p01 - k1 * p00) + k0 * k1 * r;
    const double np11 = p11 - 2.0 * k1 * p01 + k1 * k1 * (p00 + r);
    p00 = std::max(1e-3, np00);
    p01 = np01;
    p11 = std::max(1e-3, np11);
}

FishShadowTracker::FishShadowTracker(FishTrackerConfig cfg) : cfg_(cfg) {}

void FishShadowTracker::reset() noexcept {
    tracks_.clear();
    next_track_id_ = 1;
    last_update_s_ = -1e12;
}

double FishShadowTracker::rect_iou(const Rect& a, const Rect& b) noexcept {
    if (a.empty() || b.empty()) {
        return 0.0;
    }
    const int ix0 = std::max(a.x, b.x);
    const int iy0 = std::max(a.y, b.y);
    const int ix1 = std::min(a.right(), b.right());
    const int iy1 = std::min(a.bottom(), b.bottom());
    const int iw = std::max(0, ix1 - ix0);
    const int ih = std::max(0, iy1 - iy0);
    const double inter = static_cast<double>(iw) * static_cast<double>(ih);
    const double denom = static_cast<double>(a.area()) + static_cast<double>(b.area()) - inter;
    return (denom > 1e-9) ? (inter / denom) : 0.0;
}

bool FishShadowTracker::check_near_shore(double x,
                                         double y,
                                         const ImageView& water_mask_small,
                                         int frame_w,
                                         int frame_h) noexcept {
    if (water_mask_small.empty() || water_mask_small.channels() != 1 || frame_w <= 0 || frame_h <= 0) {
        return false;
    }
    const int mw = water_mask_small.width();
    const int mh = water_mask_small.height();
    const int cx = std::clamp(static_cast<int>(std::lround(x * mw / frame_w)), 0, mw - 1);
    const int cy = std::clamp(static_cast<int>(std::lround(y * mh / frame_h)), 0, mh - 1);

    // 320x180 网格半径 4px（720p 约 16px）8 方向探测：若 >=2 方向落在陆地，判定为近岸边缘带目标。
    constexpr int kR = 4;
    constexpr int kDx[8] = {-kR, 0, kR, -kR, kR, -kR, 0, kR};
    constexpr int kDy[8] = {-kR, -kR, -kR, 0, 0, kR, kR, kR};
    int land_hits = 0;
    for (int i = 0; i < 8; ++i) {
        const int nx = cx + kDx[i];
        const int ny = cy + kDy[i];
        if (nx < 0 || nx >= mw || ny < 0 || ny >= mh) {
            continue;
        }
        if (water_mask_small.row(ny)[nx] == 0) {
            ++land_hits;
        }
    }
    return land_hits >= 2;
}

TrackedFish FishShadowTracker::make_snapshot(const InternalTrack& tr, double scale) const {
    const double s = std::max(0.25, scale > 0.0 ? scale : tr.last_scale);
    TrackedFish out{};
    out.track_id = tr.id;
    out.latest = tr.latest;
    out.x = tr.kf_x.pos;
    out.y = tr.kf_y.pos;
    out.vx = tr.kf_x.vel;
    out.vy = tr.kf_y.vel;
    out.speed_720 = std::hypot(out.vx, out.vy) / s;
    out.vel_std_720 = std::sqrt(0.5 * (tr.kf_x.p11 + tr.kf_y.p11)) / s;
    out.confirm_streak = tr.confirm_streak;
    out.total_hits = tr.total_hits;
    out.miss_streak = tr.miss_streak;
    out.first_seen_s = tr.first_seen_s;
    out.last_seen_s = tr.last_seen_s;
    out.total_travel_px = tr.total_travel_px;
    out.net_displacement_px = std::hypot(tr.kf_x.pos - tr.origin_x, tr.kf_y.pos - tr.origin_y) / s;
    out.stationary_age_s = tr.stationary_age_s;
    out.near_shore = tr.near_shore;

    const bool high_conf_instant =
        (!tr.latest.from_onnx) || (tr.latest.score >= cfg_.high_conf_instant_score);
    out.confirmed = (tr.confirm_streak >= std::max(1, cfg_.min_confirm_streak)) ||
                    (tr.confirm_streak >= 1 && high_conf_instant);

    out.is_moving = (out.total_travel_px >= cfg_.moving_travel_px_720) ||
                    (out.net_displacement_px >= 10.0) ||
                    (tr.confirm_streak >= 2 && out.speed_720 >= 10.0 && out.vel_std_720 <= 65.0);

    // 仅在持续驻留超过 stationary_penalty_start_s 且几乎无位移时判定为静止暗斑并平滑降权，
    // 绝不误杀刚刷出或短停真鱼；已判静止暗斑时不给连续帧活体加分，防止久驻岸斑反超游动真鱼。
    if (!out.is_moving && tr.stationary_age_s >= cfg_.stationary_penalty_start_s &&
        out.total_travel_px < 10.0 && out.net_displacement_px < 8.0 && out.speed_720 < 5.0) {
        out.is_stationary_suspect = true;
    }

    double score = 0.50;
    if (!out.is_stationary_suspect) {
        score += std::min(0.15, 0.05 * static_cast<double>(std::max(0, tr.confirm_streak - 1)));
    }
    if (out.is_moving) {
        const double move_bonus = 0.12 + 0.007 * std::min(out.total_travel_px, 25.0) +
                                  0.0025 * std::min(out.speed_720, 60.0);
        score += std::min(0.32, move_bonus);
    }
    if (out.is_stationary_suspect) {
        const double span = std::max(0.5, cfg_.stationary_full_penalty_s - cfg_.stationary_penalty_start_s);
        const double frac = std::clamp((tr.stationary_age_s - cfg_.stationary_penalty_start_s) / span, 0.0, 1.0);
        const double max_pen = tr.near_shore ? 0.44 : 0.32;
        score -= frac * max_pen;
    }

    out.liveness_score = std::clamp(score, 0.05, 1.0);
    return out;
}

std::vector<TrackedFish> FishShadowTracker::update(double now_s,
                                                   const std::vector<FishShadow>& detections,
                                                   double scale,
                                                   const ImageView& water_mask_small,
                                                   int frame_w,
                                                   int frame_h) {
    const double s = std::max(0.25, scale);
    if (last_update_s_ > -1e11 && (now_s < last_update_s_ - 1e-6 || (now_s - last_update_s_) > 5.0)) {
        // 时间回退或长时间跨场切幕：清空陈旧历史轨迹防止跨轮错误关联。
        tracks_.clear();
    }
    last_update_s_ = now_s;

    const double sigma_a_px = cfg_.process_accel_std_720 * s;
    const double meas_var = (cfg_.meas_pos_std_720 * s) * (cfg_.meas_pos_std_720 * s);
    const double max_speed_px = cfg_.max_speed_720 * s;

    // 0. 关联前先淘汰超时过期轨迹，杜绝超过 max_track_age_s 的旧轨迹借匹配刷新 last_seen_s 复活。
    std::erase_if(tracks_, [&](const InternalTrack& tr) {
        return (tr.miss_streak > cfg_.max_miss_frames) || ((now_s - tr.last_seen_s) > cfg_.max_track_age_s);
    });

    // 1. 全体现有轨迹恒速前向预测至 now_s。
    for (auto& tr : tracks_) {
        const double dt = std::clamp(now_s - tr.last_predict_s, 0.0, 1.5);
        if (dt > 1e-6) {
            tr.kf_x.predict(dt, sigma_a_px);
            tr.kf_y.predict(dt, sigma_a_px);
            tr.last_predict_s = now_s;
        }
        tr.last_scale = s;
    }

    // 2. 构建候选匹配对（预测中心欧氏距离 + 边界框 IoU 优惠 + 同金鱼属性优先），按代价升序一对一关联。
    struct AssocEdge {
        std::size_t tr_idx = 0;
        std::size_t det_idx = 0;
        double cost = 0.0;
    };
    const double max_gate = cfg_.max_assoc_dist_720 * s;
    std::vector<AssocEdge> edges;
    edges.reserve(tracks_.size() * detections.size());
    for (std::size_t ti = 0; ti < tracks_.size(); ++ti) {
        const auto& tr = tracks_[ti];
        const double dt_since_obs = std::max(0.0, now_s - tr.last_seen_s);
        // 漏检期间适当放宽关联门控，便于遮挡复现重新接回同一轨迹。
        const double gate = max_gate + std::min(40.0 * s, dt_since_obs * 45.0 * s);
        Rect pred_box = tr.latest.box;
        if (!pred_box.empty()) {
            pred_box.x = static_cast<int>(std::lround(tr.kf_x.pos - pred_box.w * 0.5));
            pred_box.y = static_cast<int>(std::lround(tr.kf_y.pos - pred_box.h * 0.5));
        }
        for (std::size_t di = 0; di < detections.size(); ++di) {
            const auto& d = detections[di];
            const double dist = std::hypot(static_cast<double>(d.cx) - tr.kf_x.pos,
                                           static_cast<double>(d.cy) - tr.kf_y.pos);
            const double iou = rect_iou(pred_box, d.box);
            if (dist > gate && iou < cfg_.min_iou_rescue) {
                continue;
            }
            double cost = dist / s;
            if (iou >= cfg_.min_iou_rescue) {
                cost -= iou * 32.0;
            }
            if (tr.latest.is_gold != d.is_gold) {
                cost += 28.0;
            }
            edges.push_back({ti, di, cost});
        }
    }
    std::sort(edges.begin(), edges.end(), [](const AssocEdge& a, const AssocEdge& b) {
        if (a.cost != b.cost) return a.cost < b.cost;
        if (a.tr_idx != b.tr_idx) return a.tr_idx < b.tr_idx;
        return a.det_idx < b.det_idx;
    });

    std::vector<std::uint8_t> tr_matched(tracks_.size(), 0);
    std::vector<std::uint8_t> det_matched(detections.size(), 0);

    for (const auto& e : edges) {
        if (tr_matched[e.tr_idx] != 0 || det_matched[e.det_idx] != 0) {
            continue;
        }
        tr_matched[e.tr_idx] = 1;
        det_matched[e.det_idx] = 1;

        auto& tr = tracks_[e.tr_idx];
        const auto& det = detections[e.det_idx];
        const double obs_dt = now_s - tr.last_seen_s;

        // 鱼影突然掉头折返：与旧估计速度夹角 > 90° 且双侧速度显著时立即放松速度协方差，消除过冲滞后。
        if (obs_dt >= 0.03) {
            const double inst_vx = (static_cast<double>(det.cx) - tr.prev_filt_x) / obs_dt;
            const double inst_vy = (static_cast<double>(det.cy) - tr.prev_filt_y) / obs_dt;
            const double old_sp = std::hypot(tr.kf_x.vel, tr.kf_y.vel);
            const double inst_sp = std::hypot(inst_vx, inst_vy);
            if (old_sp >= 20.0 * s && inst_sp >= 20.0 * s &&
                (tr.kf_x.vel * inst_vx + tr.kf_y.vel * inst_vy) < 0.0) {
                tr.kf_x.vel *= 0.20;
                tr.kf_y.vel *= 0.20;
                tr.kf_x.boost_velocity_cov(s);
                tr.kf_y.boost_velocity_cov(s);
            }
        }

        const double before_x = tr.prev_filt_x;
        const double before_y = tr.prev_filt_y;
        tr.kf_x.update(static_cast<double>(det.cx), meas_var);
        tr.kf_y.update(static_cast<double>(det.cy), meas_var);

        const double sp = std::hypot(tr.kf_x.vel, tr.kf_y.vel);
        if (sp > max_speed_px) {
            const double k = max_speed_px / sp;
            tr.kf_x.vel *= k;
            tr.kf_y.vel *= k;
        }

        const double step_720 = std::hypot(tr.kf_x.pos - before_x, tr.kf_y.pos - before_y) / s;
        if (step_720 >= cfg_.jitter_deadzone_px_720) {
            tr.total_travel_px += step_720;
        }

        const double anchor_d_720 =
            std::hypot(tr.kf_x.pos - tr.stationary_anchor_x, tr.kf_y.pos - tr.stationary_anchor_y) / s;
        if (anchor_d_720 <= cfg_.stationary_radius_px_720) {
            if (obs_dt > 0.0) {
                tr.stationary_age_s += std::min(obs_dt, 1.5);
            }
        } else {
            tr.stationary_anchor_x = tr.kf_x.pos;
            tr.stationary_anchor_y = tr.kf_y.pos;
            tr.stationary_age_s = 0.0;
        }

        tr.prev_filt_x = tr.kf_x.pos;
        tr.prev_filt_y = tr.kf_y.pos;
        tr.latest = det;
        tr.last_seen_s = now_s;
        tr.last_predict_s = now_s;
        ++tr.confirm_streak;
        ++tr.total_hits;
        tr.miss_streak = 0;
        tr.near_shore = check_near_shore(tr.kf_x.pos, tr.kf_y.pos, water_mask_small, frame_w, frame_h);
    }

    // 3. 更新漏检轨迹并淘汰超时/连续丢检轨迹；漏检期间重置 confirm_streak（保留轨迹 ID 预测维持）。
    for (std::size_t ti = 0; ti < tracks_.size(); ++ti) {
        if (tr_matched[ti] == 0) {
            ++tracks_[ti].miss_streak;
            tracks_[ti].confirm_streak = 0;
        }
    }
    std::erase_if(tracks_, [&](const InternalTrack& tr) {
        return (tr.miss_streak > cfg_.max_miss_frames) || ((now_s - tr.last_seen_s) > cfg_.max_track_age_s);
    });

    // 4. 为未匹配检测创建新轨迹。
    for (std::size_t di = 0; di < detections.size(); ++di) {
        if (det_matched[di] != 0) {
            continue;
        }
        const auto& d = detections[di];
        InternalTrack tr{};
        tr.id = next_track_id_++;
        tr.kf_x.init(static_cast<double>(d.cx), s);
        tr.kf_y.init(static_cast<double>(d.cy), s);
        tr.latest = d;
        tr.first_seen_s = now_s;
        tr.last_seen_s = now_s;
        tr.last_predict_s = now_s;
        tr.origin_x = static_cast<double>(d.cx);
        tr.origin_y = static_cast<double>(d.cy);
        tr.stationary_anchor_x = static_cast<double>(d.cx);
        tr.stationary_anchor_y = static_cast<double>(d.cy);
        tr.prev_filt_x = static_cast<double>(d.cx);
        tr.prev_filt_y = static_cast<double>(d.cy);
        tr.confirm_streak = 1;
        tr.total_hits = 1;
        tr.miss_streak = 0;
        tr.last_scale = s;
        tr.near_shore = check_near_shore(tr.origin_x, tr.origin_y, water_mask_small, frame_w, frame_h);
        tracks_.push_back(std::move(tr));
    }

    std::vector<TrackedFish> snapshots;
    snapshots.reserve(tracks_.size());
    for (const auto& tr : tracks_) {
        snapshots.push_back(make_snapshot(tr, s));
    }
    return snapshots;
}

std::vector<TrackedFish> FishShadowTracker::active_tracks() const {
    std::vector<TrackedFish> out;
    out.reserve(tracks_.size());
    for (const auto& tr : tracks_) {
        out.push_back(make_snapshot(tr, tr.last_scale));
    }
    return out;
}

std::vector<TrackedFish> FishShadowTracker::confirmed_tracks(bool include_high_conf_first_frame) const {
    std::vector<TrackedFish> out;
    out.reserve(tracks_.size());
    for (const auto& tr : tracks_) {
        if (tr.miss_streak > 0) {
            continue;
        }
        auto snap = make_snapshot(tr, tr.last_scale);
        const bool pass_streak = (snap.confirm_streak >= std::max(1, cfg_.min_confirm_streak));
        const bool pass_high_conf =
            include_high_conf_first_frame && snap.confirm_streak >= 1 &&
            (!snap.latest.from_onnx || snap.latest.score >= cfg_.high_conf_instant_score);
        if (pass_streak || pass_high_conf) {
            out.push_back(std::move(snap));
        }
    }
    return out;
}

std::optional<TrackedFish> FishShadowTracker::find_track(int track_id) const {
    for (const auto& tr : tracks_) {
        if (tr.id == track_id) {
            return make_snapshot(tr, tr.last_scale);
        }
    }
    return std::nullopt;
}

std::optional<TrackedFish> FishShadowTracker::match_near(Point anchor_xy,
                                                         double max_dist_px_720,
                                                         double scale,
                                                         bool require_confirmed) const {
    const double s = std::max(0.25, scale);
    const double max_d = max_dist_px_720 * s;
    std::optional<TrackedFish> best;
    double best_d = max_d + 1.0;
    for (const auto& tr : tracks_) {
        if (tr.miss_streak > 0) {
            continue;
        }
        const TrackedFish snap = make_snapshot(tr, s);
        if (require_confirmed && !snap.confirmed) {
            continue;
        }
        const double d = std::hypot(snap.x - static_cast<double>(anchor_xy.x),
                                    snap.y - static_cast<double>(anchor_xy.y));
        if (d <= max_d && d < best_d) {
            best_d = d;
            best = snap;
        }
    }
    return best;
}

std::vector<FishShadow> FishShadowTracker::ranked_shadows(const Point& player_pt,
                                                          std::string_view target_quality,
                                                          bool require_confirmed,
                                                          bool include_high_conf_first_frame,
                                                          double scale) const {
    const double s = std::max(0.25, scale);
    const bool gold_first =
        (target_quality == "gold_priority" || target_quality == "golden" || target_quality == "gold_only");

    std::vector<TrackedFish> pool = require_confirmed ? confirmed_tracks(include_high_conf_first_frame) : active_tracks();
    std::erase_if(pool, [&](const TrackedFish& tf) {
        return (tf.miss_streak > 0) || !matches_target_quality(tf.latest, target_quality);
    });

    auto rank_cost = [&](const TrackedFish& tf) -> double {
        const double dist_720 =
            std::hypot(tf.x - static_cast<double>(player_pt.x), tf.y - static_cast<double>(player_pt.y)) / s;
        double cost = dist_720 - std::min(tf.latest.area_px_720, 1800) * 0.04;
        if (tf.is_moving) {
            cost -= 130.0 * std::max(0.0, tf.liveness_score - 0.50);
        }
        if (tf.is_stationary_suspect) {
            const double pen_weight = tf.near_shore ? 320.0 : 190.0;
            cost += pen_weight * std::clamp((0.55 - tf.liveness_score) / 0.50, 0.20, 1.0);
        }
        return cost;
    };

    std::sort(pool.begin(), pool.end(), [&](const TrackedFish& a, const TrackedFish& b) {
        if (gold_first && a.latest.is_gold != b.latest.is_gold) {
            return a.latest.is_gold > b.latest.is_gold;
        }
        const double ca = rank_cost(a);
        const double cb = rank_cost(b);
        if (std::abs(ca - cb) > 1e-6) {
            return ca < cb;
        }
        return a.track_id < b.track_id;
    });

    std::vector<FishShadow> out;
    out.reserve(pool.size());
    for (const auto& tf : pool) {
        out.push_back(tf.latest);
    }
    return out;
}

std::optional<TrackedFish> FishShadowTracker::select_best_track(const Point& player_pt,
                                                                std::string_view target_quality,
                                                                bool require_confirmed,
                                                                bool include_high_conf_first_frame,
                                                                double scale) const {
    const double s = std::max(0.25, scale);
    const bool gold_first =
        (target_quality == "gold_priority" || target_quality == "golden" || target_quality == "gold_only");

    std::vector<TrackedFish> pool = require_confirmed ? confirmed_tracks(include_high_conf_first_frame) : active_tracks();
    std::erase_if(pool, [&](const TrackedFish& tf) {
        return (tf.miss_streak > 0) || !matches_target_quality(tf.latest, target_quality);
    });
    if (pool.empty()) {
        return std::nullopt;
    }

    auto rank_cost = [&](const TrackedFish& tf) -> double {
        const double dist_720 =
            std::hypot(tf.x - static_cast<double>(player_pt.x), tf.y - static_cast<double>(player_pt.y)) / s;
        double cost = dist_720 - std::min(tf.latest.area_px_720, 1800) * 0.04;
        if (tf.is_moving) {
            cost -= 130.0 * std::max(0.0, tf.liveness_score - 0.50);
        }
        if (tf.is_stationary_suspect) {
            const double pen_weight = tf.near_shore ? 320.0 : 190.0;
            cost += pen_weight * std::clamp((0.55 - tf.liveness_score) / 0.50, 0.20, 1.0);
        }
        return cost;
    };

    auto best_it = std::min_element(pool.begin(), pool.end(), [&](const TrackedFish& a, const TrackedFish& b) {
        if (gold_first && a.latest.is_gold != b.latest.is_gold) {
            return a.latest.is_gold > b.latest.is_gold;
        }
        const double ca = rank_cost(a);
        const double cb = rank_cost(b);
        if (std::abs(ca - cb) > 1e-6) {
            return ca < cb;
        }
        return a.track_id < b.track_id;
    });
    return *best_it;
}

std::optional<std::pair<double, double>> FishShadowTracker::velocity_for(int track_id) const {
    const auto tr = find_track(track_id);
    if (!tr.has_value() || !tr->has_reliable_velocity(cfg_.min_reliable_speed_720)) {
        return std::nullopt;
    }
    return std::make_pair(tr->vx, tr->vy);
}

std::optional<std::pair<double, double>> FishShadowTracker::predict_position(int track_id,
                                                                             double future_t_s,
                                                                             double scale) const {
    for (const auto& tr : tracks_) {
        if (tr.id == track_id) {
            const double dt = std::max(0.0, future_t_s - tr.last_predict_s);
            const TrackedFish snap = make_snapshot(tr, scale > 0.0 ? scale : tr.last_scale);
            return snap.predict_at(dt, scale > 0.0 ? scale : tr.last_scale);
        }
    }
    return std::nullopt;
}

} // namespace petit
