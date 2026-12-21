#include "petit/pond_recheck_guard.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace petit {

namespace {

double pt_dist(Point a, Point b) noexcept {
    return std::hypot(static_cast<double>(a.x - b.x), static_cast<double>(a.y - b.y));
}

bool water_mask_on(const ImageView& water, Size frame_sz, Point p) noexcept {
    if (water.empty() || frame_sz.width <= 0 || frame_sz.height <= 0) {
        return false;
    }
    const int mx = std::clamp(p.x * water.width() / frame_sz.width, 0, water.width() - 1);
    const int my = std::clamp(p.y * water.height() / frame_sz.height, 0, water.height() - 1);
    return water.ptr(mx, my)[0] > 0;
}

} // namespace

bool detect_pond_bobber_ripple(const ImageView& frame,
                               const ImageView& water_mask,
                               Point center,
                               double scale) noexcept {
    if (frame.empty() || frame.channels() < 3 || water_mask.empty() || water_mask.channels() != 1) {
        return false;
    }
    const double s = std::max(0.25, scale);
    const double r_inner = 16.0 * s;
    const double r_outer = 54.0 * s;
    const double r_in2 = r_inner * r_inner;
    const double r_out2 = r_outer * r_outer;
    const int rad = std::max(6, static_cast<int>(std::lround(r_outer)));
    const int step = std::max(1, static_cast<int>(std::lround(2.0 * s)));
    const Size fsz{frame.width(), frame.height()};

    int bright_cyan_px = 0;
    int water_samples = 0;
    int sector_hits[4] = {0, 0, 0, 0};

    for (int dy = -rad; dy <= rad; dy += step) {
        const int py = center.y + dy;
        if (py < 0 || py >= frame.height()) continue;
        for (int dx = -rad; dx <= rad; dx += step) {
            const int d2 = dx * dx + dy * dy;
            if (static_cast<double>(d2) < r_in2 || static_cast<double>(d2) > r_out2) continue;
            const int px = center.x + dx;
            if (px < 0 || px >= frame.width()) continue;
            if (!water_mask_on(water_mask, fsz, {px, py})) continue;
            ++water_samples;

            const auto* bgr = frame.ptr(px, py);
            const int b = bgr[0];
            const int g = bgr[1];
            const int r = bgr[2];
            // 浅蓝/青白水波纹弧段：高亮且蓝绿通道明显占优或接近高亮白环。
            const bool cyan_arc = (b >= 175 && g >= 165 && (b - r) >= 18) ||
                                  (b >= 205 && g >= 200 && r >= 185);
            if (cyan_arc) {
                ++bright_cyan_px;
                const int sec = (dy >= 0 ? 2 : 0) + (dx >= 0 ? 1 : 0);
                ++sector_hits[sec];
            }
        }
    }

    if (water_samples < 16) {
        return false;
    }
    int active_sectors = 0;
    for (int c : sector_hits) {
        if (c >= 2) ++active_sectors;
    }
    return bright_cyan_px >= 10 && active_sectors >= 2;
}

double compute_pond_chain_recheck_delay_s(double scan_elapsed_s, CastStrategy strategy) noexcept {
    // 对齐 PR #805/#884/#887：CenterRecheck、FlickCast、AdaptiveFlick、IndependentReticle 统一启用连抛确认等待压缩。
    if (strategy == CastStrategy::CenterRecheck || strategy == CastStrategy::FlickCast ||
        strategy == CastStrategy::AdaptiveFlick || strategy == CastStrategy::IndependentReticle) {
        const double clamped_scan = std::max(0.0, scan_elapsed_s);
        return std::clamp(0.075 - clamped_scan, 0.036, 0.075);
    }
    return 0.120;
}

PondRecheckEscapeGuard::PondRecheckEscapeGuard(Point drop_xy,
                                               bool gold_target,
                                               double scale,
                                               PondRecheckEscapeConfig cfg)
    : drop_xy_(drop_xy),
      gold_target_(gold_target),
      scale_(std::max(0.25, scale)),
      cfg_(cfg),
      next_check_at_(cfg.check_after_s) {}

void PondRecheckEscapeGuard::reset_for_interrupt() noexcept {
    no_fish_streak_ = 0;
    empty_streak_ = 0;
    pending_escape_ = false;
}

bool PondRecheckEscapeGuard::defer_escape(bool ready) noexcept {
    // 对齐 PR #805：无论 CenterRecheck 还是 FlickCast，均延迟一帧交由常规等咬循环复核咬钩/弹窗。
    pending_escape_ = ready;
    return false;
}

bool PondRecheckEscapeGuard::probe_contact_ripple(const ImageView& frame,
                                                  const ImageView& water,
                                                  double elapsed_s) noexcept {
    const Point center = anchored_bobber_xy_.value_or(drop_xy_);
    bool ring = detect_pond_bobber_ripple(frame, water, center, scale_);
    if (!ring && pt_dist(center, drop_xy_) > cfg_.drop_fallback_dist_720 * scale_) {
        // 锚定浮漂偏离原落点较远时，允许原落点处的新水波纹否决提前收竿。
        ring = detect_pond_bobber_ripple(frame, water, drop_xy_, scale_);
    }
    if (ring && !splash_seen_) {
        // 仅过滤落水初期第一圈飞溅波纹。
        if (elapsed_s < 1.2) {
            landing_ring_ = true;
            splash_seen_ = true;
            return false;
        }
        splash_seen_ = true;
    }
    if (!ring) {
        if (landing_ring_) {
            landing_ring_ = false;
        }
        return false;
    }
    if (!landing_ring_) {
        ripple_seen_ = true;
        return true;
    }
    return false;
}

bool PondRecheckEscapeGuard::is_duplicate_view(const ImageView& frame) {
    if (frame.empty() || frame.channels() < 3) {
        return false;
    }
    const int h = frame.height();
    const int w = frame.width();
    const int y0 = h / 6;
    const int y1 = (7 * h) / 8;
    const int x0 = w / 8;
    const int x1 = (7 * w) / 8;
    std::vector<std::uint8_t> cur;
    const int step_y = std::max(3, (y1 - y0) / 36);
    const int step_x = std::max(3, (x1 - x0) / 48);
    cur.reserve(static_cast<std::size_t>(((y1 - y0) / step_y + 1) * ((x1 - x0) / step_x + 1) * 3));
    for (int y = y0; y < y1; y += step_y) {
        for (int x = x0; x < x1; x += step_x) {
            const auto* p = frame.ptr(x, y);
            cur.push_back(p[0]);
            cur.push_back(p[1]);
            cur.push_back(p[2]);
        }
    }
    if (!prev_view_sig_.empty() && prev_view_sig_ == cur) {
        return true;
    }
    prev_view_sig_ = std::move(cur);
    return false;
}

bool PondRecheckEscapeGuard::check(const ImageView& frame,
                                   double now_s,
                                   double bite_start_s,
                                   const SegmentFn& segment_fn,
                                   const DetectBobberFn& detect_bobber_fn,
                                   const DetectFishFn& detect_fish_fn,
                                   const DetectFishFn& detect_weak_fish_fn) {
    if (ripple_seen_ || frame.empty()) {
        return false;
    }
    const double elapsed_s = std::max(0.0, now_s - bite_start_s);
    const bool due = pending_escape_ ||
                     (elapsed_s >= cfg_.check_after_s && elapsed_s >= next_check_at_) ||
                     (elapsed_s < cfg_.check_after_s && elapsed_s >= next_ripple_at_);
    if (!due) {
        // 两次鱼影采样之间复用最近水域掩膜监测浅蓝水波纹弧段，不增加额外 AI 推理。
        if (!recent_water_.empty() && (now_s - water_at_) <= cfg_.check_interval_s) {
            (void)probe_contact_ripple(frame, recent_water_.view(), elapsed_s);
        }
        return false;
    }

    // 过滤重复画面（排除 HUD/时钟区域）。
    if (is_duplicate_view(frame)) {
        return false;
    }

    bool confirming = pending_escape_;
    pending_escape_ = false;
    if (elapsed_s >= cfg_.check_after_s) {
        next_check_at_ = elapsed_s + cfg_.check_interval_s;
    }

    Image water_mask;
    int water_px = 0;
    if (segment_fn) {
        auto seg = segment_fn(frame);
        if (!seg.first.empty() && seg.second >= cfg_.min_water_px) {
            water_mask = std::move(seg.first);
            water_px = seg.second;
            if (!anchored_bobber_xy_.has_value() && detect_bobber_fn) {
                const auto cand = detect_bobber_fn(frame, water_mask.view());
                if (cand.has_value() &&
                    pt_dist(*cand, drop_xy_) > cfg_.check_radius_720 * scale_) {
                    // 忽略偏离落点过远的伪浮漂候选。
                    pending_bobber_xy_.reset();
                } else if (cand.has_value()) {
                    const bool confirmed_static =
                        pending_bobber_xy_.has_value() &&
                        pt_dist(*cand, *pending_bobber_xy_) <= cfg_.bobber_static_tol_720 * scale_;
                    if (confirmed_static) {
                        anchored_bobber_xy_ = *cand;
                        no_fish_streak_ = 0;
                        empty_streak_ = 0;
                        confirming = false;
                    } else {
                        pending_bobber_xy_ = *cand;
                    }
                } else {
                    pending_bobber_xy_.reset();
                }
            }
            recent_water_ = water_mask.clone();
            recent_water_px_ = water_px;
            water_at_ = now_s;
            if (probe_contact_ripple(frame, water_mask.view(), elapsed_s)) {
                return false;
            }
        } else {
            // 水域分割坍塌时不提前收竿，重置防误判计数。
            reset_for_interrupt();
            return false;
        }
    }

    if (elapsed_s < cfg_.check_after_s) {
        next_ripple_at_ = elapsed_s + (landing_ring_ ? 0.12 : 0.25);
        return false;
    }

    const Point ref = anchored_bobber_xy_.value_or(drop_xy_);
    const ImageView wm_view = water_mask.empty() ? recent_water_.view() : water_mask.view();
    std::vector<FishShadow> detected;
    if (confirming && detect_weak_fish_fn) {
        detected = detect_weak_fish_fn(frame, wm_view);
    } else if (detect_fish_fn) {
        detected = detect_fish_fn(frame, wm_view);
    }

    if (detected.empty()) {
        no_fish_streak_ = 0;
        if (elapsed_s < cfg_.empty_check_after_s) {
            return false;
        }
        ++empty_streak_;
        if (confirming && empty_streak_ > cfg_.empty_miss_streak) {
            return true;
        }
        return defer_escape(empty_streak_ >= cfg_.empty_miss_streak);
    }

    empty_streak_ = 0;
    double nearest_dist = std::numeric_limits<double>::infinity();
    for (const auto& f : detected) {
        const Point fc{f.box.x + f.box.w / 2, f.box.y + f.box.h / 2};
        nearest_dist = std::min(nearest_dist, pt_dist(fc, ref));
    }

    // 金鱼目标豁免 stale 阶段收窄，延长容忍窗口。
    const bool stale = (elapsed_s >= cfg_.stale_check_after_s) && !gold_target_;
    const double eff_radius = (stale ? cfg_.stale_radius_720 : cfg_.check_radius_720) * scale_;
    if (nearest_dist <= eff_radius) {
        // 若落水波纹与咬钩接触重叠，浮漂近处有鱼影也立即触发保护。
        if (landing_ring_ && nearest_dist <= 90.0 * scale_) {
            ripple_seen_ = true;
            landing_ring_ = false;
        }
        no_fish_streak_ = 0;
        return false;
    }

    ++no_fish_streak_;
    const int required = cfg_.miss_streak + (gold_target_ ? 1 : 0);
    if (confirming && no_fish_streak_ > required) {
        return true;
    }
    return defer_escape(no_fish_streak_ >= required);
}

} // namespace petit
