#include "petit/explore_auto_sprint.hpp"

#include <algorithm>
#include <array>
#include <cmath>

#include "petit/tasks.hpp"

namespace petit {

namespace {

constexpr double kPi = 3.14159265358979323846;

inline bool is_joystick_knob_pixel(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    std::uint8_t hh = 0, ss = 0, vv = 0;
    bgr_to_hsv_pixel(b, g, r, hh, ss, vv);
    (void)hh;
    return vv >= 200 && ss <= 65;
}

} // namespace

const char* auto_sprint_suppress_reason_to_string(AutoSprintSuppressReason reason) noexcept {
    switch (reason) {
        case AutoSprintSuppressReason::None: return "none";
        case AutoSprintSuppressReason::Disabled: return "disabled";
        case AutoSprintSuppressReason::DialogueGuard: return "dialogue_guard";
        case AutoSprintSuppressReason::Fishing: return "fishing";
        case AutoSprintSuppressReason::Indoor: return "indoor";
        case AutoSprintSuppressReason::LowStamina: return "low_stamina";
        case AutoSprintSuppressReason::NotMainWorldHud: return "not_main_world_hud";
        case AutoSprintSuppressReason::NotOuterRing: return "not_outer_ring";
        case AutoSprintSuppressReason::DwellNotElapsed: return "dwell_not_elapsed";
        case AutoSprintSuppressReason::AlreadySprinting: return "already_sprinting";
        case AutoSprintSuppressReason::PollInterval: return "poll_interval";
        case AutoSprintSuppressReason::Cooldown: return "cooldown";
    }
    return "unknown";
}

bool is_joystick_sample_outer_ring(const TouchTimelineSample& sample, double min_ratio) noexcept {
    if (sample.event_kind != TouchEventKind::Down && sample.event_kind != TouchEventKind::Move) {
        return false;
    }
    if (sample.outer_radius_px <= 1e-6) {
        return false;
    }
    const double ratio = sample.actual_radius_px / sample.outer_radius_px;
    return ratio >= std::clamp(min_ratio, 0.50, 1.0);
}

bool detect_joystick_outer_ring_active(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    const Point center = mapper.point("joystick_center");
    const double s = std::max(0.25, mapper.scale());
    const int half = std::max(24, static_cast<int>(std::lround(118.0 * s)));
    const Rect roi = Rect{center.x - half, center.y - half, half * 2 + 1, half * 2 + 1}
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (roi.empty()) {
        return false;
    }

    constexpr double kCoreMax2 = 42.0 * 42.0;
    constexpr double kOuterMin2 = 64.0 * 64.0;
    constexpr double kOuterMax2 = 114.0 * 114.0;
    const double inv_s = 1.0 / s;

    int core_total = 0;
    int core_bright = 0;
    std::array<int, 12> sec_total{};
    std::array<int, 12> sec_bright{};

    const int sc = frame_bgr.channels();
    const int step = (s >= 1.4) ? 2 : 1;
    for (int y = roi.y; y < roi.bottom(); y += step) {
        const std::uint8_t* row = frame_bgr.row(y);
        const double dy = static_cast<double>(y - center.y) * inv_s;
        const double dy2 = dy * dy;
        for (int x = roi.x; x < roi.right(); x += step) {
            const double dx = static_cast<double>(x - center.x) * inv_s;
            const double d2 = dx * dx + dy2;
            const bool in_core = (d2 <= kCoreMax2);
            const bool in_outer = (!in_core && d2 >= kOuterMin2 && d2 <= kOuterMax2);
            if (!in_core && !in_outer) {
                continue;
            }
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(sc);
            const bool bright = is_joystick_knob_pixel(p[0], p[1], p[2]);
            if (in_core) {
                ++core_total;
                if (bright) ++core_bright;
            } else {
                const double ang = std::atan2(dy, dx);
                const int sec = std::clamp(
                    static_cast<int>(std::floor((ang + kPi) * (12.0 / (2.0 * kPi)))),
                    0,
                    11);
                ++sec_total[static_cast<std::size_t>(sec)];
                if (bright) ++sec_bright[static_cast<std::size_t>(sec)];
            }
        }
    }

    if (core_total < 16) {
        return false;
    }
    // 12 扇区 + 60° 滑动窗口：消除正上/正下/正左/正右跨扇区边界劈裂。
    double max_win_frac = 0.0;
    double min_win_frac = 1.0;
    int best_win = -1;
    for (int i = 0; i < 12; ++i) {
        const int j = (i + 1) % 12;
        const int tot = sec_total[static_cast<std::size_t>(i)] + sec_total[static_cast<std::size_t>(j)];
        if (tot < 24) continue;
        const int br = sec_bright[static_cast<std::size_t>(i)] + sec_bright[static_cast<std::size_t>(j)];
        const double frac = static_cast<double>(br) / static_cast<double>(tot);
        if (frac > max_win_frac) {
            max_win_frac = frac;
            best_win = i;
        }
        if (frac < min_win_frac) {
            min_win_frac = frac;
        }
    }
    if (best_win < 0) {
        return false;
    }
    const int opp_i = (best_win + 6) % 12;
    const int opp_j = (best_win + 7) % 12;
    const int opp_tot = sec_total[static_cast<std::size_t>(opp_i)] + sec_total[static_cast<std::size_t>(opp_j)];
    const double opp_frac =
        (opp_tot > 0)
            ? static_cast<double>(sec_bright[static_cast<std::size_t>(opp_i)] +
                                  sec_bright[static_cast<std::size_t>(opp_j)]) /
                  static_cast<double>(opp_tot)
            : 0.0;
    const double core_frac = static_cast<double>(core_bright) / static_cast<double>(core_total);

    // 摇杆推到外圈：60° 窗口存在高亮白滑块，且显著高于对侧窗口与中心区（防纯白地面全屏误判）。
    return max_win_frac >= 0.24 && (max_win_frac - opp_frac) >= 0.18 && (max_win_frac - core_frac) >= 0.12 &&
           min_win_frac <= 0.35;
}

ExploreAutoSprintController::ExploreAutoSprintController(ExploreAutoSprintConfig cfg) noexcept
    : cfg_(cfg) {}

void ExploreAutoSprintController::reset() noexcept {
    outer_ring_since_s_ = -1.0;
    sprint_engaged_ = false;
}

ExploreAutoSprintDecision ExploreAutoSprintController::evaluate(
    const ExploreAutoSprintObservation& obs) noexcept {
    ExploreAutoSprintDecision dec{};

    auto suppress_and_maybe_release = [&](AutoSprintSuppressReason reason, bool allow_release) {
        outer_ring_since_s_ = -1.0;
        if (allow_release && sprint_engaged_) {
            dec.should_release_sprint = true;
            sprint_engaged_ = false;
        }
        dec.reason = reason;
        return dec;
    };

    if (!cfg_.enabled) {
        return suppress_and_maybe_release(AutoSprintSuppressReason::Disabled, false);
    }
    if (obs.in_dialogue_guard) {
        return suppress_and_maybe_release(AutoSprintSuppressReason::DialogueGuard, false);
    }
    if (obs.is_fishing) {
        return suppress_and_maybe_release(AutoSprintSuppressReason::Fishing, true);
    }
    if (obs.is_indoor) {
        return suppress_and_maybe_release(AutoSprintSuppressReason::Indoor, true);
    }
    if (obs.low_stamina) {
        return suppress_and_maybe_release(AutoSprintSuppressReason::LowStamina, true);
    }
    if (!obs.has_main_world_hud) {
        return suppress_and_maybe_release(AutoSprintSuppressReason::NotMainWorldHud, true);
    }
    if (!obs.movement_outer_ring_active) {
        outer_ring_since_s_ = -1.0;
        sprint_engaged_ = false;
        dec.reason = AutoSprintSuppressReason::NotOuterRing;
        return dec;
    }

    if (outer_ring_since_s_ < 0.0 || obs.now_s < outer_ring_since_s_) {
        outer_ring_since_s_ = obs.now_s;
    }
    if ((obs.now_s - outer_ring_since_s_) < cfg_.outer_ring_dwell_s) {
        dec.reason = AutoSprintSuppressReason::DwellNotElapsed;
        return dec;
    }

    if (obs.is_sprinting) {
        sprint_engaged_ = true;
        dec.reason = AutoSprintSuppressReason::AlreadySprinting;
        return dec;
    }

    if ((obs.now_s - last_poll_s_) < cfg_.poll_interval_s) {
        dec.reason = AutoSprintSuppressReason::PollInterval;
        return dec;
    }
    last_poll_s_ = obs.now_s;

    if ((obs.now_s - last_tap_s_) < cfg_.cooldown_s) {
        dec.reason = AutoSprintSuppressReason::Cooldown;
        return dec;
    }

    last_tap_s_ = obs.now_s;
    sprint_engaged_ = true;
    dec.should_tap_sprint = true;
    dec.reason = AutoSprintSuppressReason::None;
    return dec;
}

ExploreAutoSprintDecision ExploreAutoSprintController::step_and_maybe_tap(
    TaskContext& ctx,
    const ImageView& frame_bgr,
    double now_s,
    bool in_dialogue_guard,
    bool is_fishing,
    bool is_indoor,
    bool low_stamina,
    bool has_main_world_hud) {
    ExploreAutoSprintObservation obs{};
    obs.now_s = now_s;
    obs.in_dialogue_guard = in_dialogue_guard;
    obs.is_fishing = is_fishing;
    obs.is_indoor = is_indoor;
    obs.low_stamina = low_stamina;
    obs.has_main_world_hud = has_main_world_hud;

    if (cfg_.enabled && !in_dialogue_guard && !is_fishing && !is_indoor && !low_stamina &&
        has_main_world_hud && ctx.mapper != nullptr) {
        obs.movement_outer_ring_active = detect_joystick_outer_ring_active(frame_bgr, *ctx.mapper);
        if (obs.movement_outer_ring_active) {
            obs.is_sprinting = detect_is_sprinting(frame_bgr, *ctx.mapper);
        }
    }

    const ExploreAutoSprintDecision dec = evaluate(obs);
    if (dec.should_tap_sprint && ctx.touch != nullptr && ctx.mapper != nullptr) {
        const Point sp = ctx.mapper->point("sprint_button");
        (void)ctx.touch->click(sp.x, sp.y);
    }
    return dec;
}

} // namespace petit
