#include "petit/fishing_tuning_profile.hpp"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <string>
#include <string_view>

#include "petit/common/runtime/log.hpp"

namespace petit {

namespace {

void read_bool_field(const JsonValue& obj,
                     std::string_view key,
                     bool& dst,
                     PondTuningParseReport* report) {
    if (const auto* v = obj.find(key); v != nullptr && v->is_bool()) {
        dst = v->as_bool();
        if (report != nullptr) {
            report->record_applied(key, false);
        }
    }
}

void read_int_field(const JsonValue& obj,
                    std::string_view key,
                    int lo,
                    int hi,
                    int& dst,
                    PondTuningParseReport* report) {
    if (const auto* v = obj.find(key); v != nullptr && v->is_number()) {
        const double n = v->as_double();
        if (std::isfinite(n)) {
            // 先在浮点域钳制再四舍五入，防止超大有限值（如 1e20）触发 std::lround 未定义行为。
            const double lo_d = static_cast<double>(lo);
            const double hi_d = static_cast<double>(hi);
            const double clamped_d = std::clamp(n, lo_d, hi_d);
            const int clamped = static_cast<int>(std::lround(clamped_d));
            const bool was_clamped = (n < lo_d - 0.5) || (n > hi_d + 0.5);
            dst = clamped;
            if (report != nullptr) {
                const PondTuningClampDiagnostic diag{
                    std::string(key), n, static_cast<double>(clamped), lo_d, hi_d};
                report->record_applied(key, was_clamped, was_clamped ? &diag : nullptr);
            }
        }
    }
}

void read_double_field(const JsonValue& obj,
                       std::string_view key,
                       double lo,
                       double hi,
                       double& dst,
                       PondTuningParseReport* report) {
    if (const auto* v = obj.find(key); v != nullptr && v->is_number()) {
        const double n = v->as_double();
        if (std::isfinite(n)) {
            const double clamped = std::clamp(n, lo, hi);
            const bool was_clamped = std::abs(clamped - n) > 1e-9;
            dst = clamped;
            if (report != nullptr) {
                const PondTuningClampDiagnostic diag{std::string(key), n, clamped, lo, hi};
                report->record_applied(key, was_clamped, was_clamped ? &diag : nullptr);
            }
        }
    }
}

void apply_pond_hot_tuning_object(const JsonValue& obj,
                                  PondHotTuningProfile& dst,
                                  PondTuningParseReport* report) {
    if (!obj.is_object()) {
        return;
    }

    // 1. 进瞄首帧、镜头平移重标定与护栏（9 项）
    read_double_field(obj, "first_snap_pred_max_720", 60.0, 220.0, dst.first_snap_pred_max_720, report);
    read_double_field(obj, "camera_shift_pred_max_720", 120.0, 360.0, dst.camera_shift_pred_max_720, report);
    read_double_field(obj, "camera_shift_bob_max_720", 180.0, 480.0, dst.camera_shift_bob_max_720, report);
    read_double_field(obj, "first_snap_retry_window_s", 0.15, 1.20, dst.first_snap_retry_window_s, report);
    read_double_field(obj, "dragged_red_pullback_wait_ms", 0.0, 200.0, dst.dragged_red_pullback_wait_ms, report);
    read_double_field(obj, "bobber_jump_filter_px_720", 160.0, 600.0, dst.bobber_jump_filter_px_720, report);
    read_double_field(obj, "near_clamp_soft_retry_dist_720", 0.0, 200.0, dst.near_clamp_soft_retry_dist_720, report);
    read_double_field(obj, "cast_hold_before_drag_s", 0.08, 0.35, dst.cast_hold_before_drag_s, report);
    read_double_field(obj, "first_jump_glide_guard_s", 0.16, 0.80, dst.first_jump_glide_guard_s, report);
    read_double_field(obj, "first_jump_frac_override", 0.0, 0.99, dst.first_jump_frac_override, report);
    read_double_field(obj, "v040_inflight_fresh_s", 0.0, 0.25, dst.v040_inflight_fresh_s, report);
    read_double_field(obj, "max_stick_radius_720", 114.0, 560.0, dst.max_stick_radius_720, report);
    read_double_field(obj, "min_drag_x_720", 280.0, 960.0, dst.min_drag_x_720, report);
    read_double_field(obj, "min_drag_y_720", 40.0, 320.0, dst.min_drag_y_720, report);
    read_double_field(obj, "aim_min_loop_period_ms", 0.0, 120.0, dst.aim_min_loop_period_ms, report);
    read_double_field(obj, "cold_gain_prior_cap", 0.0, 2.5, dst.cold_gain_prior_cap, report);

    // 2. 实线收心微调与松手距离门控（10 项）
    read_double_field(obj, "solid_zero_nudge_max_dist_720", 18.0, 65.0, dst.solid_zero_nudge_max_dist_720, report);
    read_double_field(obj, "solid_zero_nudge_low_conf_dist_720", 14.0, 50.0,
                      dst.solid_zero_nudge_low_conf_dist_720, report);
    read_double_field(obj, "solid_zero_nudge_max_dy_720", 12.0, 60.0, dst.solid_zero_nudge_max_dy_720, report);
    read_double_field(obj, "solid_one_nudge_max_dist_720", 28.0, 80.0, dst.solid_one_nudge_max_dist_720, report);
    read_double_field(obj, "solid_wide_max_dist_720", 40.0, 100.0, dst.solid_wide_max_dist_720, report);
    read_double_field(obj, "solid_edge_saturated_max_dist_720", 30.0, 100.0,
                      dst.solid_edge_saturated_max_dist_720, report);
    read_double_field(obj, "solid_inner_edge_max_dist_720", 50.0, 120.0, dst.solid_inner_edge_max_dist_720, report);
    read_double_field(obj, "solid_dead_center_min_conf", 0.45, 0.65, dst.solid_dead_center_min_conf, report);
    read_double_field(obj, "solid_confirm_sleep_ms", 34.0, 80.0, dst.solid_confirm_sleep_ms, report);
    read_bool_field(obj, "allow_outer_solid_frame1_seed", dst.allow_outer_solid_frame1_seed, report);
    read_int_field(obj, "verify_max_passes", 4, 10, dst.verify_max_passes, report);

    // 3. 白线单岸可达包络、预转向物理模型与拐角脱困（21 项）
    read_double_field(obj, "side_level_max_dx_wl_720", 180.0, 540.0, dst.side_level_max_dx_wl_720, report);
    read_double_field(obj, "upper_bank_min_cy_720", 150.0, 260.0, dst.upper_bank_min_cy_720, report);
    read_double_field(obj, "upper_bank_same_side_max_dist_720", 200.0, 520.0,
                      dst.upper_bank_same_side_max_dist_720, report);
    read_double_field(obj, "upper_bank_default_max_dist_720", 180.0, 480.0,
                      dst.upper_bank_default_max_dist_720, report);
    read_double_field(obj, "lower_bank_max_cy_720", 470.0, 650.0, dst.lower_bank_max_cy_720, report);
    read_double_field(obj, "corner_wrong_side_block_heading_deg", 30.0, 120.0,
                      dst.corner_wrong_side_block_heading_deg, report);
    read_double_field(obj, "opposite_side_max_dx_720", 10.0, 360.0, dst.opposite_side_max_dx_720, report);
    read_double_field(obj, "pre_cast_turn_min_mag", 0.40, 0.85, dst.pre_cast_turn_min_mag, report);
    read_double_field(obj, "pre_cast_turn_large_dur_s", 0.08, 0.30, dst.pre_cast_turn_large_dur_s, report);
    read_double_field(obj, "pre_cast_turn_settle_s", 0.02, 0.20, dst.pre_cast_turn_settle_s, report);
    read_double_field(obj, "pre_cast_turn_skip_deg", 12.0, 50.0, dst.pre_cast_turn_skip_deg, report);
    read_double_field(obj, "shore_approach_trigger_px_720", 0.0, 180.0, dst.shore_approach_trigger_px_720, report);
    read_double_field(obj, "shore_approach_target_px_720", 12.0, 90.0, dst.shore_approach_target_px_720, report);
    read_double_field(obj, "sector_clamp_realign_min_deg", 12.0, 90.0, dst.sector_clamp_realign_min_deg, report);
    read_double_field(obj, "inner_blind_zone_max_dist_720", 110.0, 200.0, dst.inner_blind_zone_max_dist_720, report);
    read_bool_field(obj, "enable_sector_clamp_realign", dst.enable_sector_clamp_realign, report);
    read_int_field(obj, "corner_bounce_forward_steps", 1, 10, dst.corner_bounce_forward_steps, report);
    read_double_field(obj, "corner_bounce_cooldown_s", 1.0, 6.0, dst.corner_bounce_cooldown_s, report);
    read_double_field(obj, "corner_bounce_escape_step_s", 0.0, 0.70, dst.corner_bounce_escape_step_s, report);
    read_int_field(obj, "corner_turn_post_steps", 1, 4, dst.corner_turn_post_steps, report);
    read_double_field(obj, "corner_turn_cooldown_s", 0.20, 1.20, dst.corner_turn_cooldown_s, report);
    read_double_field(obj, "corner_defer_max_heading_err_deg", 20.0, 105.0,
                      dst.corner_defer_max_heading_err_deg, report);
    read_bool_field(obj, "clamp_turn_strict_water_side", dst.clamp_turn_strict_water_side, report);
    read_bool_field(obj, "nn_white_line_fast_path", dst.nn_white_line_fast_path, report);

    // 4. 收线确认窗与普通鱼连点拍频（4 项；Shift Left：30 FPS 下 <33.3ms 会帧间丢点致收线超时，强制下限 >=36ms）
    read_double_field(obj, "reel_confirm_min_s", 0.07, 0.30, dst.reel_confirm_min_s, report);
    read_double_field(obj, "reel_confirm_fallback_s", 0.09, 0.40, dst.reel_confirm_fallback_s, report);
    read_double_field(obj, "reel_pulse_hold_ms", 36.0, 90.0, dst.reel_pulse_hold_ms, report);
    read_double_field(obj, "reel_pulse_gap_ms", 20.0, 90.0, dst.reel_pulse_gap_ms, report);
}

// 严守 MinGW TLS 安全红线：仅存放纯 POD 裸指针，绝不在 thread_local 中放置非平凡析构对象。
thread_local const PondHotTuningProfile* g_tl_pond_hot_tuning = nullptr;
thread_local ScopedPondHotTuningProfile* g_tl_pond_hot_top_scope = nullptr;

} // namespace

void PondTuningParseReport::record_applied(std::string_view key,
                                           bool was_clamped,
                                           const PondTuningClampDiagnostic* diag) {
    ++applied_count;
    // 若后续高优先级节（如嵌套子对象）覆盖了同名字段，移除先前同键的钳制记录避免误报。
    clamped.erase(
        std::remove_if(clamped.begin(), clamped.end(),
                       [&](const PondTuningClampDiagnostic& d) { return d.key == key; }),
        clamped.end());
    if (was_clamped && diag != nullptr) {
        clamped.push_back(*diag);
    }
}

std::string PondTuningParseReport::format_clamp_warnings() const {
    if (clamped.empty()) {
        return {};
    }
    std::ostringstream oss;
    oss << "[PondTuning] 检测到 " << clamped.size() << " 项配置超出安全范围并已自动钳制: ";
    for (std::size_t i = 0; i < clamped.size(); ++i) {
        const auto& c = clamped[i];
        if (i > 0) {
            oss << "; ";
        }
        oss << c.key << "=" << c.raw_value << " -> " << c.clamped_value
            << " (范围 [" << c.min_value << ", " << c.max_value << "])";
    }
    return oss.str();
}

void apply_pond_tuning_json_object(const JsonValue& obj,
                                   PondTuningConfig& dst,
                                   PondTuningParseReport* report,
                                   bool read_tuning_file,
                                   bool prefer_legacy_alias_override) {
    if (!obj.is_object()) {
        return;
    }
    if (read_tuning_file) {
        if (const auto* tf = obj.find("tuning_file"); tf != nullptr && tf->is_string()) {
            dst.tuning_file = tf->as_string();
            if (report != nullptr) {
                report->record_applied("tuning_file", false);
            }
        }
    }
    read_double_field(obj, "hot_reload_interval_s", 0.5, 30.0, dst.hot_reload_interval_s, report);
    read_bool_field(obj, "water_watch_enabled", dst.water_watch_enabled, report);
    read_int_field(obj, "water_watch_slice_ms", 20, 200, dst.water_watch_slice_ms, report);
    read_double_field(obj, "water_watch_min_score", 10.0, 120.0, dst.water_watch_min_score, report);
    read_double_field(obj, "water_watch_false_brake_cooldown_s", 0.2, 10.0,
                      dst.water_watch_false_brake_cooldown_s, report);
    read_double_field(obj, "water_watch_confirm_fail_cooldown_s", 0.2, 10.0,
                      dst.water_watch_confirm_fail_cooldown_s, report);
    read_bool_field(obj, "water_watch_during_guide_back", dst.water_watch_during_guide_back, report);
    read_bool_field(obj, "allow_fish_during_turn", dst.allow_fish_during_turn, report);
    read_bool_field(obj, "prefer_closest_fish", dst.prefer_closest_fish, report);
    read_bool_field(obj, "skip_confirm_when_still", dst.skip_confirm_when_still, report);
    read_bool_field(obj, "direct_turn_to_fish_on_sight", dst.direct_turn_to_fish_on_sight, report);
    read_double_field(obj, "confirm_min_score", 20.0, 95.0, dst.confirm_min_score, report);
    read_double_field(obj, "confirm_match_radius_720", 60.0, 260.0, dst.confirm_match_radius_720, report);
    read_double_field(obj, "turn_to_fish_mag", 0.35, 0.90, dst.turn_to_fish_mag, report);
    read_int_field(obj, "corner_red_sidestep_ms", 0, 400, dst.corner_red_sidestep_ms, report);
    read_double_field(obj, "wl_min_fish_cy_720", 95.0, 360.0, dst.wl_min_fish_cy_720, report);
    read_double_field(obj, "wl_max_fish_cy_720", 360.0, 680.0, dst.wl_max_fish_cy_720, report);
    read_double_field(obj, "wl_max_fish_dist_720", 120.0, 560.0, dst.wl_max_fish_dist_720, report);
    read_double_field(obj, "confirm_settle_moving_s", 0.04, 0.40, dst.confirm_settle_moving_s, report);
    read_double_field(obj, "confirm_settle_still_s", 0.02, 0.40, dst.confirm_settle_still_s, report);
    read_int_field(obj, "post_move_lost_recoveries", 1, 15, dst.post_move_lost_recoveries, report);
    read_bool_field(obj, "skip_pitch_after_catch_if_fish", dst.skip_pitch_after_catch_if_fish, report);
    read_int_field(obj, "post_fish_pitch_passes", 0, 3, dst.post_fish_pitch_passes, report);
    read_double_field(obj, "cruise_step_s", 0.0, 1.5, dst.cruise_step_s, report);
    read_double_field(obj, "wl_fast_bite_timeout_s", 5.0, 40.0, dst.wl_fast_bite_timeout_s, report);
    read_double_field(obj, "wl_knock_silence_s", 4.5, 12.0, dst.wl_knock_silence_s, report);
    read_bool_field(obj, "fast_bite", dst.fast_bite, report);
    read_bool_field(obj, "allow_visual_toast_catch_fallback", dst.allow_visual_toast_catch_fallback, report);
    read_double_field(obj, "post_reel_wait_s", 0.15, 2.5, dst.post_reel_wait_s, report);
    if (prefer_legacy_alias_override) {
        // TaskProfile 深度合并场景：基础层写规范键，合并对象中出现别名说明上层热更/覆写显式设置了它。
        read_bool_field(obj, "running_mode", dst.running_mode, report);
        read_int_field(obj, "running_mode_target_laps", 0, 100, dst.running_mode_target_laps, report);
        read_bool_field(obj, "patrol_only", dst.running_mode, report);
        read_int_field(obj, "target_laps", 0, 100, dst.running_mode_target_laps, report);
    } else {
        // 单层 JSON 场景：规范键优先级高于历史别名。
        read_bool_field(obj, "patrol_only", dst.running_mode, report);
        read_bool_field(obj, "running_mode", dst.running_mode, report);
        read_int_field(obj, "target_laps", 0, 100, dst.running_mode_target_laps, report);
        read_int_field(obj, "running_mode_target_laps", 0, 100, dst.running_mode_target_laps, report);
    }
}

void apply_pond_hot_tuning_json(const JsonValue& root,
                                PondHotTuningProfile& dst,
                                PondTuningParseReport* report) {
    if (!root.is_object()) {
        return;
    }
    apply_pond_hot_tuning_object(root, dst, report);
    if (const auto* sec = root.find("pond_hot_tuning"); sec != nullptr && sec->is_object()) {
        apply_pond_hot_tuning_object(*sec, dst, report);
        for (const std::string_view sub_key : {"aim_tuning", "gate_tuning", "reel_tuning", "hot_tuning"}) {
            if (const auto* sub = sec->find(sub_key); sub != nullptr && sub->is_object()) {
                apply_pond_hot_tuning_object(*sub, dst, report);
            }
        }
    }
    for (const std::string_view sec_key : {"aim_tuning", "gate_tuning", "reel_tuning", "hot_tuning"}) {
        if (const auto* sub = root.find(sec_key); sub != nullptr && sub->is_object()) {
            apply_pond_hot_tuning_object(*sub, dst, report);
        }
    }
}

void apply_pond_tuning_root_json(const JsonValue& root,
                                 PondTuningConfig& tuning_dst,
                                 PondHotTuningProfile* hot_dst,
                                 PondTuningParseReport* report,
                                 bool read_tuning_file,
                                 bool prefer_legacy_alias_override) {
    if (!root.is_object()) {
        return;
    }
    apply_pond_tuning_json_object(root, tuning_dst, report, read_tuning_file, prefer_legacy_alias_override);
    if (hot_dst != nullptr) {
        apply_pond_hot_tuning_json(root, *hot_dst, report);
    }
    if (const auto* nested = root.find("pond_tuning"); nested != nullptr && nested->is_object()) {
        apply_pond_tuning_json_object(*nested, tuning_dst, report, read_tuning_file, prefer_legacy_alias_override);
        if (hot_dst != nullptr) {
            apply_pond_hot_tuning_json(*nested, *hot_dst, report);
        }
    }
}

void log_pond_tuning_clamp_warnings(const PondTuningParseReport& report,
                                    std::string_view source) {
    if (!report.has_clamps()) {
        return;
    }
    std::string msg = report.format_clamp_warnings();
    if (!source.empty()) {
        msg += " [source=";
        msg.append(source);
        msg += "]";
    }
    common::Logger::instance().log(common::LogLevel::Warn, "pond_tuning", msg, /*to_stderr=*/true);
}

bool has_active_pond_hot_tuning() noexcept {
    return g_tl_pond_hot_tuning != nullptr;
}

const PondHotTuningProfile& active_pond_hot_tuning() noexcept {
    static const PondHotTuningProfile kDefault{};
    return g_tl_pond_hot_tuning != nullptr ? *g_tl_pond_hot_tuning : kDefault;
}

ScopedPondHotTuningProfile::ScopedPondHotTuningProfile(const PondHotTuningProfile* profile) noexcept
    : prev_(g_tl_pond_hot_tuning),
      prev_scope_(g_tl_pond_hot_top_scope),
      owner_thread_(std::this_thread::get_id()) {
    if (profile != nullptr) {
        installed_ = profile;
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = this;
        }
        g_tl_pond_hot_tuning = profile;
        g_tl_pond_hot_top_scope = this;
        active_ = true;
    }
}

ScopedPondHotTuningProfile::ScopedPondHotTuningProfile(const ResourceResolver* resolver)
    : owned_(resolver != nullptr ? load_fishing_tuning_profile(resolver) : nullptr),
      prev_(g_tl_pond_hot_tuning),
      prev_scope_(g_tl_pond_hot_top_scope),
      owner_thread_(std::this_thread::get_id()) {
    if (owned_ != nullptr) {
        installed_ = &owned_->pond_hot_tuning;
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = this;
        }
        g_tl_pond_hot_tuning = installed_;
        g_tl_pond_hot_top_scope = this;
        active_ = true;
    }
}

ScopedPondHotTuningProfile::~ScopedPondHotTuningProfile() noexcept {
    // 跨线程或未安装时绝不触碰 TLS；同线程非 LIFO 乱序析构时缝合子节点，防止悬空 UAF。
    if (!active_ || std::this_thread::get_id() != owner_thread_) {
        return;
    }
    if (child_scope_ == nullptr &&
        g_tl_pond_hot_top_scope == this &&
        g_tl_pond_hot_tuning == installed_) {
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = nullptr;
        }
        g_tl_pond_hot_tuning = prev_;
        g_tl_pond_hot_top_scope = prev_scope_;
    } else if (child_scope_ != nullptr) {
        child_scope_->prev_ = prev_;
        child_scope_->prev_scope_ = prev_scope_;
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = child_scope_;
        }
    }
}

bool ScopedPondHotTuningProfile::update(const PondHotTuningProfile* profile) noexcept {
    if (std::this_thread::get_id() != owner_thread_) {
        return false;
    }
    if (active_) {
        if (child_scope_ != nullptr ||
            g_tl_pond_hot_top_scope != this ||
            g_tl_pond_hot_tuning != installed_) {
            return false;
        }
    } else {
        if (g_tl_pond_hot_top_scope != prev_scope_ || g_tl_pond_hot_tuning != prev_) {
            return false;
        }
    }
    owned_.reset();
    if (profile != nullptr) {
        if (!active_ && prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = this;
        }
        installed_ = profile;
        g_tl_pond_hot_tuning = installed_;
        g_tl_pond_hot_top_scope = this;
        active_ = true;
        return true;
    }
    if (active_) {
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = nullptr;
        }
        g_tl_pond_hot_tuning = prev_;
        g_tl_pond_hot_top_scope = prev_scope_;
        installed_ = nullptr;
        active_ = false;
    }
    return true;
}

bool ScopedPondHotTuningProfile::refresh(const ResourceResolver* resolver) {
    if (std::this_thread::get_id() != owner_thread_) {
        return false;
    }
    if (active_) {
        if (child_scope_ != nullptr ||
            g_tl_pond_hot_top_scope != this ||
            g_tl_pond_hot_tuning != installed_) {
            return false;
        }
    } else {
        if (g_tl_pond_hot_top_scope != prev_scope_ || g_tl_pond_hot_tuning != prev_) {
            return false;
        }
    }
    if (resolver != nullptr) {
        auto next = load_fishing_tuning_profile(resolver);
        if (next != nullptr) {
            if (!active_ && prev_scope_ != nullptr) {
                prev_scope_->child_scope_ = this;
            }
            installed_ = &next->pond_hot_tuning;
            g_tl_pond_hot_tuning = installed_;
            g_tl_pond_hot_top_scope = this;
            active_ = true;
            owned_ = std::move(next);
            return true;
        }
    }
    if (active_) {
        if (prev_scope_ != nullptr) {
            prev_scope_->child_scope_ = nullptr;
        }
        g_tl_pond_hot_tuning = prev_;
        g_tl_pond_hot_top_scope = prev_scope_;
        installed_ = nullptr;
        active_ = false;
        owned_.reset();
    }
    return true;
}

} // namespace petit
