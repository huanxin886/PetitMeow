#include "petit/tasks_v2.hpp"
#include "../../task_internal.hpp"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/common/text/sha256.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/json_lite.hpp"
#include "petit/ort_session.hpp"
#include "petit/runtime_file_utils.hpp"

namespace petit {

// ---- PatrolFishingConfig & S1 首次触控前校验 / PiConfigAck v2 ----

namespace {

std::string read_stamp_str_field(const JsonValue& stamp, std::string_view camel, std::string_view snake) {
    if (const auto* v = stamp.find(camel); v && v->is_string()) return v->as_string();
    if (const auto* v = stamp.find(snake); v && v->is_string()) return v->as_string();
    return {};
}

std::optional<int> read_stamp_int_field(const JsonValue& stamp, std::string_view camel, std::string_view snake) {
    const JsonValue* v = stamp.find(camel);
    if (!v) v = stamp.find(snake);
    if (!v || !v->is_number()) return std::nullopt;
    const double d = v->as_double(0.0);
    if (!std::isfinite(d) || std::abs(d - std::round(d)) > 1e-9) return std::nullopt;
    return static_cast<int>(std::llround(d));
}

JsonValue build_patrol_semantic_values_obj(const PatrolFishingConfig& cfg, std::string_view action_name) {
    const std::string eff_action =
        action_name.empty() ? std::string("PetitCoastalFishing") : std::string(action_name);
    const std::string norm_patrol_mode = (cfg.patrol_mode == "one_way") ? "one_way" : "loop";
    const std::string norm_shore_mode = (cfg.shore_mode == "legacy_1d") ? "legacy_1d" : "contour_2d";
    const int eff_max_catches = cfg.effective_max_catches();

    // 16 键严格对齐 S1/SP-01 跨端语义子集契约：map_nav_to_start/nav_mode 经强校验后投影到 use_map/effective_*，
    // 保持与既有 16 键黄金哈希零漂移（JsonValue::Object 自动按 ASCII 升序序列化）。
    JsonValue obj = JsonValue::object();
    obj.set("action", eff_action);
    obj.set("auto_claim_footprints", cfg.effective_auto_claim_footprints());
    obj.set("catch_limit_active", !cfg.patrol_only && (eff_max_catches > 0));
    obj.set("continuous_sprint", cfg.effective_continuous_sprint());
    obj.set("custom_stop", cfg.custom_stop);
    obj.set("effective_auto_nav_to_coast", cfg.effective_auto_nav_to_coast());
    obj.set("effective_max_catches", eff_max_catches);
    obj.set("effective_patrol_seconds", cfg.effective_patrol_seconds());
    obj.set("effective_use_cached_map", cfg.effective_use_cached_map());
    obj.set("effective_use_map", cfg.effective_use_map());
    obj.set("patrol_mode", norm_patrol_mode);
    obj.set("patrol_only", cfg.patrol_only);
    obj.set("schema_version", 2);
    obj.set("shore_mode", norm_shore_mode);
    obj.set("use_map", cfg.effective_use_map());
    obj.set("use_onnx", cfg.use_onnx);
    return obj;
}

bool is_whitespace_only(std::string_view sv) {
    for (unsigned char ch : sv) {
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') return false;
    }
    return true;
}

} // namespace

std::string sha256_hex_lower(std::string_view data) {
    return common::sha256_hex_lower(data);
}

std::string format_patrol_semantic_values_json(const PatrolFishingConfig& cfg, std::string_view action_name) {
    return build_patrol_semantic_values_obj(cfg, action_name).dump();
}

namespace {

void apply_pier_tuning_json_obj(const JsonValue& obj, PierBypassTuningConfig& dst) {
    if (!obj.is_object()) return;
    auto rd_bool = [&](std::string_view k, bool& out) {
        if (const auto* v = obj.find(k); v && v->is_bool()) out = v->as_bool();
    };
    auto rd_int = [&](std::string_view k, int lo, int hi, int& out) {
        if (const auto* v = obj.find(k); v && v->is_number()) {
            out = std::clamp(v->as_int(out), lo, hi);
        }
    };
    auto rd_dbl = [&](std::string_view k, double lo, double hi, double& out) {
        if (const auto* v = obj.find(k); v && v->is_number()) {
            const double d = v->as_double(out);
            if (std::isfinite(d)) out = std::clamp(d, lo, hi);
        }
    };
    rd_bool("texture_filter_enabled", dst.texture_filter_enabled);
    rd_int("texture_grad_thr", 2, 60, dst.texture_grad_thr);
    rd_dbl("texture_min_grad_ratio", 0.0, 0.80, dst.texture_min_grad_ratio);
    rd_int("texture_min_comp_area_720", 500, 30000, dst.texture_min_comp_area_720);

    rd_dbl("tidal_ratio_guard", 0.05, 0.90, dst.tidal_ratio_guard);
    rd_int("tidal_ahead_min_px", 4000, 120000, dst.tidal_ahead_min_px);
    rd_int("tidal_feet_min_px", 2000, 60000, dst.tidal_feet_min_px);
    rd_int("under_feet_min_px", 1500, 50000, dst.under_feet_min_px);
    rd_int("eff_feet_min_px", 1500, 50000, dst.eff_feet_min_px);
    rd_int("eff_feet_front_min_px", 1000, 40000, dst.eff_feet_front_min_px);
    rd_int("ahead_min_px", 4000, 80000, dst.ahead_min_px);
    rd_int("total_min_px", 6000, 120000, dst.total_min_px);
    rd_int("total_ahead_min_px", 2000, 60000, dst.total_ahead_min_px);

    rd_dbl("phase1_deadline_s", 3.0, 30.0, dst.phase1_deadline_s);
    rd_dbl("phase1_wide_deadline_s", 5.0, 40.0, dst.phase1_wide_deadline_s);
    rd_dbl("phase1_wide_blind_s", 1.0, 15.0, dst.phase1_wide_blind_s);
    rd_dbl("phase2_deadline_s", 2.0, 20.0, dst.phase2_deadline_s);
    rd_dbl("phase2_wide_deadline_s", 2.0, 25.0, dst.phase2_wide_deadline_s);
    rd_dbl("step_mag", 0.45, 1.0, dst.step_mag);
    rd_dbl("inland_grass_abort", 0.05, 0.85, dst.inland_grass_abort);
    rd_dbl("inland_snow_abort", 0.05, 0.85, dst.inland_snow_abort);
    rd_dbl("inland_sand_floor", 0.0, 0.40, dst.inland_sand_floor);
    rd_dbl("inland_low_sand_grass_abort", 0.02, 0.70, dst.inland_low_sand_grass_abort);
    rd_dbl("inland_low_sand_snow_abort", 0.02, 0.70, dst.inland_low_sand_snow_abort);

    rd_bool("pure_yaw_steer_enabled", dst.pure_yaw_steer_enabled);
    rd_dbl("pure_yaw_hug_walk_deg", 0.0, 45.0, dst.pure_yaw_hug_walk_deg);
    rd_dbl("pure_yaw_aw_turn_thresh", 0.08, 0.65, dst.pure_yaw_aw_turn_thresh);
    rd_dbl("pure_yaw_target_offset_px", 0.0, 90.0, dst.pure_yaw_target_offset_px);
    rd_dbl("pure_yaw_target_ocean_ratio", 0.15, 0.55, dst.pure_yaw_target_ocean_ratio);
    rd_dbl("pure_yaw_k_bearing", 0.1, 4.0, dst.pure_yaw_k_bearing);
    rd_dbl("pure_yaw_k_dist", 0.05, 2.0, dst.pure_yaw_k_dist);
    rd_dbl("pure_yaw_k_ocean", 0.0, 300.0, dst.pure_yaw_k_ocean);
    rd_dbl("pure_yaw_max_dx", 8.0, 110.0, dst.pure_yaw_max_dx);
    rd_dbl("pure_yaw_max_inland_dx", 0.0, 80.0, dst.pure_yaw_max_inland_dx);
    rd_dbl("uturn_min_turn_px", 300.0, 1400.0, dst.uturn_min_turn_px);
    rd_dbl("uturn_fallback_yaw_px", 450.0, 1800.0, dst.uturn_fallback_yaw_px);
    rd_int("phase1_clear_total_max_px", 1000, 40000, dst.phase1_clear_total_max_px);
    rd_int("phase1_clear_side_max_px", 500, 20000, dst.phase1_clear_side_max_px);
    rd_dbl("v037_first_jump_frac", 0.50, 0.96, dst.v037_first_jump_frac);
    rd_dbl("v037_min_solid_conf", 0.40, 0.85, dst.v037_min_solid_conf);
    rd_dbl("v037_occluded_max_dist_720", 18.0, 140.0, dst.v037_occluded_max_dist_720);
    rd_bool("v037_require_real_fish_obs", dst.v037_require_real_fish_obs);
    rd_dbl("v037_release_max_drift_720", 4.0, 36.0, dst.v037_release_max_drift_720);
    rd_dbl("v037_nudge_settle_s", 0.04, 0.30, dst.v037_nudge_settle_s);
    rd_dbl("v037_release_max_dist_720", 12.0, 60.0, dst.v037_release_max_dist_720);
    rd_dbl("v037_micro_sweep_step_720", 6.0, 30.0, dst.v037_micro_sweep_step_720);
}

bool load_pier_tuning_file(const std::string& path, PierBypassTuningConfig& dst) {
    constexpr std::size_t kMaxPierTuningFileBytes = 256u * 1024u;
    if (path.empty()) return false;
    std::string text;
    if (!common::read_bounded_file(path, kMaxPierTuningFileBytes, text) || text.empty()) return false;
    auto parsed = parse_json(text);
    if (!parsed.ok() || !parsed.value.is_object()) return false;
    if (const auto* nested = parsed.value.find("pier_tuning"); nested && nested->is_object()) {
        apply_pier_tuning_json_obj(*nested, dst);
    } else {
        apply_pier_tuning_json_obj(parsed.value, dst);
    }
    return true;
}

// 保留直接修改 C++ 结构体字段的调用方/单测覆写（不覆盖未修改的默认值，允许 profile/file 生效）。
void overlay_non_default_pier_fields(const PierBypassTuningConfig& src, PierBypassTuningConfig& dst) {
    const PierBypassTuningConfig def{};
    auto cp_b = [&](bool PierBypassTuningConfig::*m) {
        if (src.*m != def.*m) dst.*m = src.*m;
    };
    auto cp_i = [&](int PierBypassTuningConfig::*m) {
        if (src.*m != def.*m) dst.*m = src.*m;
    };
    auto cp_d = [&](double PierBypassTuningConfig::*m) {
        if (std::abs(src.*m - def.*m) > 1e-12) dst.*m = src.*m;
    };
    cp_b(&PierBypassTuningConfig::texture_filter_enabled);
    cp_i(&PierBypassTuningConfig::texture_grad_thr);
    cp_d(&PierBypassTuningConfig::texture_min_grad_ratio);
    cp_i(&PierBypassTuningConfig::texture_min_comp_area_720);
    cp_d(&PierBypassTuningConfig::tidal_ratio_guard);
    cp_i(&PierBypassTuningConfig::tidal_ahead_min_px);
    cp_i(&PierBypassTuningConfig::tidal_feet_min_px);
    cp_i(&PierBypassTuningConfig::under_feet_min_px);
    cp_i(&PierBypassTuningConfig::eff_feet_min_px);
    cp_i(&PierBypassTuningConfig::eff_feet_front_min_px);
    cp_i(&PierBypassTuningConfig::ahead_min_px);
    cp_i(&PierBypassTuningConfig::total_min_px);
    cp_i(&PierBypassTuningConfig::total_ahead_min_px);
    cp_d(&PierBypassTuningConfig::phase1_deadline_s);
    cp_d(&PierBypassTuningConfig::phase1_wide_deadline_s);
    cp_d(&PierBypassTuningConfig::phase1_wide_blind_s);
    cp_d(&PierBypassTuningConfig::phase2_deadline_s);
    cp_d(&PierBypassTuningConfig::phase2_wide_deadline_s);
    cp_d(&PierBypassTuningConfig::step_mag);
    cp_d(&PierBypassTuningConfig::inland_grass_abort);
    cp_d(&PierBypassTuningConfig::inland_snow_abort);
    cp_d(&PierBypassTuningConfig::inland_sand_floor);
    cp_d(&PierBypassTuningConfig::inland_low_sand_grass_abort);
    cp_d(&PierBypassTuningConfig::inland_low_sand_snow_abort);
    cp_b(&PierBypassTuningConfig::pure_yaw_steer_enabled);
    cp_d(&PierBypassTuningConfig::pure_yaw_hug_walk_deg);
    cp_d(&PierBypassTuningConfig::pure_yaw_aw_turn_thresh);
    cp_d(&PierBypassTuningConfig::pure_yaw_target_offset_px);
    cp_d(&PierBypassTuningConfig::pure_yaw_target_ocean_ratio);
    cp_d(&PierBypassTuningConfig::pure_yaw_k_bearing);
    cp_d(&PierBypassTuningConfig::pure_yaw_k_dist);
    cp_d(&PierBypassTuningConfig::pure_yaw_k_ocean);
    cp_d(&PierBypassTuningConfig::pure_yaw_max_dx);
    cp_d(&PierBypassTuningConfig::pure_yaw_max_inland_dx);
    cp_d(&PierBypassTuningConfig::uturn_min_turn_px);
    cp_d(&PierBypassTuningConfig::uturn_fallback_yaw_px);
    cp_i(&PierBypassTuningConfig::phase1_clear_total_max_px);
    cp_i(&PierBypassTuningConfig::phase1_clear_side_max_px);
    cp_d(&PierBypassTuningConfig::v037_first_jump_frac);
    cp_d(&PierBypassTuningConfig::v037_min_solid_conf);
    cp_d(&PierBypassTuningConfig::v037_occluded_max_dist_720);
    cp_b(&PierBypassTuningConfig::v037_require_real_fish_obs);
    cp_d(&PierBypassTuningConfig::v037_release_max_drift_720);
    cp_d(&PierBypassTuningConfig::v037_nudge_settle_s);
    cp_d(&PierBypassTuningConfig::v037_release_max_dist_720);
    cp_d(&PierBypassTuningConfig::v037_micro_sweep_step_720);
}

} // namespace

PierBypassTuningConfig resolve_effective_pier_tuning(const PierBypassTuningConfig& cfg,
                                                     std::string* out_source,
                                                     const ResourceResolver* resolver) {
    // 优先级：C++ 默认值 < task_profiles/fishing.json:pier_tuning < 外部调试文件 < 单次任务 inline pier_tuning。
    PierBypassTuningConfig eff{};
    std::string src = "default";
    if (resolver != nullptr) {
        const auto prof = load_fishing_tuning_profile(resolver);
        if (prof != nullptr && prof->has_data) {
            eff = prof->pier_tuning;
            src = "profile:fishing.json";
        }
    }
    eff.tuning_file = cfg.tuning_file;
    eff.has_inline_override = cfg.has_inline_override;
    eff.inline_override_json = cfg.inline_override_json;

    std::string candidate_file = cfg.tuning_file;
    if (candidate_file.empty()) {
#if defined(__ANDROID__) && defined(PETIT_DEBUG_LOG)
        candidate_file = "/data/local/tmp/petit_pier_tuning.json";
#endif
    }
    if (!candidate_file.empty()) {
        if (load_pier_tuning_file(candidate_file, eff)) {
            eff.tuning_file = candidate_file;
            src = (src == "default") ? ("file:" + candidate_file) : (src + "+file:" + candidate_file);
        }
    }
    overlay_non_default_pier_fields(cfg, eff);
    if (cfg.has_inline_override && !cfg.inline_override_json.empty()) {
        auto parsed = parse_json(cfg.inline_override_json);
        if (parsed.ok() && parsed.value.is_object()) {
            apply_pier_tuning_json_obj(parsed.value, eff);
        }
        src = (src == "default") ? "inline" : (src + "+inline");
    } else if (cfg.has_inline_override) {
        src = (src == "default") ? "inline" : (src + "+inline");
    }
    if (out_source != nullptr) *out_source = src;
    return eff;
}

namespace {

double parse_non_neg_double_lenient(const JsonValue* v) {
    if (!v) return 0.0;
    if (v->is_number()) {
        const double d = v->as_double(0.0);
        return std::isfinite(d) ? std::max(0.0, d) : 0.0;
    }
    if (v->is_string() && !v->as_string().empty()) {
        return std::max(0.0, common::parse_double(v->as_string()).value_or(0.0));
    }
    return 0.0;
}

// 统一解析 PatrolFishingConfig 全部字段；strict=false 时容错夹紧（兼容旧配置），strict=true 时按 S1 契约强校验拒收。
bool parse_patrol_config_fields(const JsonValue& obj,
                                PatrolFishingConfig& cfg,
                                bool strict,
                                std::string& reject_code,
                                std::string& reject_reason) {
    auto fail = [&](std::string code, std::string reason) -> bool {
        reject_code = std::move(code);
        reject_reason = std::move(reason);
        return false;
    };
    auto rd_bool = [&](std::string_view key, bool& dst) -> bool {
        const JsonValue* v = obj.find(key);
        if (!v) return true;
        if (!v->is_bool()) return !strict || fail("CONFIG_TYPE_MISMATCH", "字段 " + std::string(key) + " 必须为布尔类型");
        dst = v->as_bool();
        return true;
    };
    auto rd_int = [&](std::string_view key, int lo, int hi, int& dst, bool allow_str_lenient = false) -> bool {
        const JsonValue* v = obj.find(key);
        if (!v) return true;
        if (!strict) {
            if (allow_str_lenient) {
                dst = static_cast<int>(std::lround(std::clamp(parse_non_neg_double_lenient(v),
                                                              static_cast<double>(lo), static_cast<double>(hi))));
            } else if (v->is_number()) {
                dst = std::clamp(v->as_int(dst), lo, hi);
            }
            return true;
        }
        if (!v->is_number()) return fail("CONFIG_TYPE_MISMATCH", "字段 " + std::string(key) + " 必须为整数");
        const double d = v->as_double(0.0);
        if (!std::isfinite(d) || std::abs(d - std::round(d)) > 1e-9) {
            return fail("CONFIG_TYPE_MISMATCH", "字段 " + std::string(key) + " 必须为有限整数");
        }
        const long long iv = std::llround(d);
        if (iv < lo || iv > hi) {
            return fail("CONFIG_OUT_OF_RANGE", "字段 " + std::string(key) + "=" + std::to_string(iv) +
                                                   " 超出允许范围 [" + std::to_string(lo) + ", " + std::to_string(hi) + "]");
        }
        dst = static_cast<int>(iv);
        return true;
    };
    auto rd_dbl = [&](std::string_view key, double lo, double hi, double& dst, bool allow_str_lenient = false) -> bool {
        const JsonValue* v = obj.find(key);
        if (!v) return true;
        if (!strict) {
            if (allow_str_lenient) dst = std::clamp(parse_non_neg_double_lenient(v), lo, hi);
            else if (v->is_number()) dst = std::clamp(v->as_double(dst), lo, hi);
            return true;
        }
        if (!v->is_number()) return fail("CONFIG_TYPE_MISMATCH", "字段 " + std::string(key) + " 必须为数值");
        const double d = v->as_double(0.0);
        if (!std::isfinite(d)) return fail("CONFIG_TYPE_MISMATCH", "字段 " + std::string(key) + " 必须为有限数值");
        if (d < lo || d > hi) return fail("CONFIG_OUT_OF_RANGE", "字段 " + std::string(key) + " 超出允许范围");
        dst = d;
        return true;
    };
    auto rd_str = [&](std::string_view key, std::string& dst) -> bool {
        const JsonValue* v = obj.find(key);
        if (!v) return true;
        if (!v->is_string()) return !strict || fail("CONFIG_TYPE_MISMATCH", "字段 " + std::string(key) + " 必须为字符串");
        dst = v->as_string();
        return true;
    };

    if (!rd_int("max_catches", 0, 200, cfg.max_catches)) {
        return false;
    }
    if (const JsonValue* pm = obj.find("patrol_minutes"); pm != nullptr) {
        if (!strict) {
            if (pm->is_number()) {
                const double d = pm->as_double(0.0);
                if (std::isfinite(d)) {
                    cfg.patrol_minutes = (d <= 0.0) ? 0.0 : std::clamp(d, 0.05, 180.0);
                }
            }
        } else {
            if (!pm->is_number()) {
                return fail("CONFIG_TYPE_MISMATCH", "字段 patrol_minutes 必须为数值");
            }
            const double d = pm->as_double(0.0);
            if (!std::isfinite(d)) {
                return fail("CONFIG_TYPE_MISMATCH", "字段 patrol_minutes 必须为有限数值");
            }
            if (!(d == 0.0 || (d >= 0.05 && d <= 180.0))) {
                return fail("CONFIG_OUT_OF_RANGE", "字段 patrol_minutes 超出允许范围（0 或 [0.05, 180]）");
            }
            cfg.patrol_minutes = d;
        }
    }
    if (!rd_int("custom_target_catches", 0, 999, cfg.custom_target_catches, true) ||
        !rd_dbl("custom_max_duration_minutes", 0.0, 1440.0, cfg.custom_max_duration_minutes, true) ||
        !rd_int("no_catch_stop_minutes", 0, 999, cfg.no_catch_stop_minutes, true) ||
        !rd_dbl("bite_timeout_s", 8.0, 40.0, cfg.bite_timeout_s) ||
        !rd_dbl("reel_timeout_s", 15.0, 120.0, cfg.reel_timeout_s) ||
        !rd_dbl("contour_offset_px", 45.0, 220.0, cfg.contour_offset_px_720) ||
        !rd_bool("avoid_competition", cfg.avoid_competition) ||
        !rd_bool("auto_eat", cfg.auto_eat) ||
        !rd_bool("auto_refill_food_bag", cfg.auto_refill_food_bag) ||
        !rd_bool("auto_resupply_food", cfg.auto_resupply_food) ||
        !rd_int("resupply_shop_loops", 1, 50, cfg.resupply_shop_loops) ||
        !rd_int("max_resupplies", 1, 10, cfg.max_resupplies) ||
        !rd_bool("auto_claim_footprints", cfg.auto_claim_footprints) ||
        !rd_bool("custom_stop", cfg.custom_stop) ||
        !rd_bool("ocr_catch_name", cfg.ocr_catch_name) ||
        !rd_bool("auto_radiant_screenshot", cfg.radiant_screenshot.enabled) ||
        !rd_bool("radiant_screenshot_mask_uid", cfg.radiant_screenshot.mask_uid) ||
        !rd_bool("gentle_redline", cfg.gentle_redline) ||
        !rd_bool("use_knock_audio", cfg.use_knock_audio) ||
        !rd_bool("motion_lead", cfg.motion_lead) ||
        !rd_bool("auto_calibrate_reticle", cfg.auto_calibrate_reticle) ||
        !rd_bool("reticle_motion_lead", cfg.reticle_motion_lead) ||
        !rd_bool("use_onnx", cfg.use_onnx) ||
        !rd_bool("patrol_only", cfg.patrol_only) ||
        !rd_bool("map_nav_to_start", cfg.map_nav_to_start) ||
        !rd_bool("init_start_point", cfg.init_start_point) ||
        !rd_bool("use_map", cfg.use_map) ||
        !rd_bool("continuous_sprint", cfg.continuous_sprint) ||
        !rd_bool("use_cached_map", cfg.use_cached_map) ||
        !rd_bool("auto_nav_to_coast", cfg.auto_nav_to_coast) ||
        !rd_bool("enable_visit_unstuck", cfg.enable_visit_unstuck) ||
        !rd_bool("auto_jump", cfg.auto_jump) ||
        !rd_str("island_id", cfg.island_id) ||
        !rd_str("visit_star_code", cfg.visit_star_code) ||
        !rd_str("route_material", cfg.route_material) ||
        !rd_str("custom_hsv", cfg.custom_hsv) ||
        !rd_str("radiant_screenshot_dir", cfg.radiant_screenshot.dir) ||
        !rd_str("pier_tuning_file", cfg.pier_tuning.tuning_file)) {
        return false;
    }
    if (const JsonValue* v = obj.find("nav_mode"); v != nullptr) {
        if (!v->is_string()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 nav_mode 必须为字符串");
        } else if (!v->as_string().empty() || strict) {
            const std::string& nm = v->as_string();
            if (nm != "coastal_visual" && nm != "river_visual" && nm != "map_patrol" && nm != "white_line") {
                if (strict) return fail("CONFIG_INVALID_ENUM", "未知 nav_mode=" + nm);
            } else {
                cfg.nav_mode = nm;
            }
        }
    }
    if (const JsonValue* v = obj.find("map_checkpoint_density"); v != nullptr) {
        if (!v->is_string()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 map_checkpoint_density 必须为字符串");
        } else if (!v->as_string().empty() || strict) {
            const std::string& d = v->as_string();
            if (d != "low" && d != "medium" && d != "high") {
                if (strict) return fail("CONFIG_INVALID_ENUM", "未知 map_checkpoint_density=" + d);
            } else {
                cfg.map_checkpoint_density = d;
            }
        }
    }
    if (const JsonValue* v = obj.find("map_nav_timeout_s"); v != nullptr) {
        if (!v->is_number()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 map_nav_timeout_s 必须为数字");
        } else {
            const double t = v->as_double(90.0);
            if (!std::isfinite(t) || t < 15.0 || t > 600.0) {
                if (strict) return fail("CONFIG_OUT_OF_RANGE", "字段 map_nav_timeout_s 超出范围 [15, 600]");
            } else {
                cfg.map_nav_timeout_s = t;
            }
        }
    }
    if (const JsonValue* v = obj.find("sun_hours"); v != nullptr && v->is_string()) {
        (void)common::parse_sun_hours_hhmm(v->as_string(), cfg.sunrise, cfg.sunset);
    }
    const bool has_map_nav_to_start = (obj.find("map_nav_to_start") != nullptr);
    const bool has_legacy_use_map = (obj.find("use_map") != nullptr);
    if (has_map_nav_to_start && !has_legacy_use_map) {
        cfg.use_map = cfg.map_nav_to_start || (cfg.nav_mode == "map_patrol");
    } else if (has_legacy_use_map && !has_map_nav_to_start) {
        cfg.map_nav_to_start = cfg.use_map;
    }
    parse_footprints_schedule_json(obj, cfg.footprints_schedule);
    if (const JsonValue* v = obj.find("resupply_recipe"); v != nullptr) {
        if (!v->is_string()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 resupply_recipe 必须为字符串");
        } else if (!v->as_string().empty()) {
            cfg.resupply_recipe = v->as_string();
            cfg.has_explicit_resupply_recipe = true;
        }
    }
    if (const JsonValue* v = obj.find("resupply_max_quality"); v != nullptr) {
        if (!v->is_string()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 resupply_max_quality 必须为字符串");
        } else if (!v->as_string().empty()) {
            cfg.resupply_max_quality = v->as_string();
        }
    }

    if (const JsonValue* cs = obj.find("continuous_sprint");
        strict || (cs != nullptr && cs->is_bool())) {
        cfg.sprint_mode = cfg.continuous_sprint ? PatrolSprintMode::Always : PatrolSprintMode::Off;
    }
    if (const JsonValue* v = obj.find("sprint_mode"); v != nullptr) {
        if (!v->is_string()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 sprint_mode 必须为字符串");
        } else if (!v->as_string().empty() || strict) {
            PatrolSprintMode parsed_sprint = cfg.sprint_mode;
            if (!try_parse_patrol_sprint_mode(v->as_string(), parsed_sprint)) {
                if (strict) return fail("CONFIG_INVALID_ENUM", "未知 sprint_mode=" + v->as_string());
            } else {
                cfg.sprint_mode = parsed_sprint;
                cfg.sprint_mode_explicit = true;
                cfg.continuous_sprint = (parsed_sprint != PatrolSprintMode::Off);
            }
        }
    }
    if (const JsonValue* v = obj.find("patrol_mode"); v != nullptr) {
        if (!v->is_string()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 patrol_mode 必须为字符串");
        } else if (strict) {
            const std::string& m = v->as_string();
            if (m != "loop" && m != "one_way") return fail("CONFIG_INVALID_ENUM", "未知 patrol_mode=" + m);
            cfg.patrol_mode = m;
        } else if (!v->as_string().empty()) {
            cfg.patrol_mode = v->as_string();
        }
    }
    if (const JsonValue* v = obj.find("shore_mode"); v != nullptr) {
        if (!v->is_string()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 shore_mode 必须为字符串");
        } else if (strict) {
            const std::string& raw = v->as_string();
            if (raw != "contour_2d" && raw != "legacy_1d") return fail("CONFIG_INVALID_ENUM", "未知 shore_mode=" + raw);
            cfg.shore_mode = raw;
        } else if (!v->as_string().empty()) {
            cfg.shore_mode = (v->as_string() == "legacy_1d") ? "legacy_1d" : "contour_2d";
        }
    }
    if (const JsonValue* v = obj.find("target_quality"); v != nullptr) {
        if (!v->is_string()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 target_quality 必须为字符串");
        } else if (strict) {
            const std::string& q = v->as_string();
            if (q != "all" && q != "gold_priority" && q != "small" && q != "medium" && q != "large" && q != "golden") {
                return fail("CONFIG_INVALID_ENUM", "未知 target_quality=" + q);
            }
            cfg.target_quality = q;
        } else if (!v->as_string().empty()) {
            cfg.target_quality = v->as_string();
        }
    }
    if (const JsonValue* v = obj.find("cast_strategy"); v != nullptr) {
        if (!v->is_string()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 cast_strategy 必须为字符串");
        } else if (!v->as_string().empty() || strict) {
            CastStrategy parsed_strategy = cfg.cast_strategy;
            if (!try_parse_cast_strategy(v->as_string(), parsed_strategy, /*allow_normalize=*/!strict)) {
                if (strict) return fail("CONFIG_INVALID_ENUM", "未知 cast_strategy=" + v->as_string());
            } else {
                cfg.cast_strategy = parsed_strategy;
            }
        }
    }
    if (const JsonValue* v = obj.find("pier_tuning"); v != nullptr) {
        if (!v->is_object()) {
            if (strict) return fail("CONFIG_TYPE_MISMATCH", "字段 pier_tuning 必须为 JSON 对象");
        } else {
            apply_pier_tuning_json_obj(*v, cfg.pier_tuning);
            cfg.pier_tuning.has_inline_override = true;
            cfg.pier_tuning.inline_override_json = v->dump();
        }
    }
    return true;
}

} // namespace

PatrolFishingConfig PatrolFishingConfig::from_json(std::string_view json_text, double default_offset) {
    PatrolFishingConfig cfg{};
    cfg.offset_px_720 = default_offset;
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    std::string ignored_code, ignored_reason;
    (void)parse_patrol_config_fields(parsed.value, cfg, /*strict=*/false, ignored_code, ignored_reason);
    return cfg;
}

PatrolConfigValidationResult parse_and_validate_patrol_fishing_config(std::string_view json_text,
                                                                      double default_offset,
                                                                      std::string_view action_name) {
    PatrolConfigValidationResult res{};
    res.config.offset_px_720 = default_offset;

    auto reject = [&](std::string code, std::string reason) -> PatrolConfigValidationResult {
        res.ok = false;
        res.reject_code = std::move(code);
        res.reject_reason = std::move(reason);
        res.canonical_actual_values_json = format_patrol_semantic_values_json(res.config, action_name);
        res.semantic_hash = sha256_hex_lower(res.canonical_actual_values_json);
        return res;
    };

    if (is_whitespace_only(json_text)) {
        res.canonical_actual_values_json = format_patrol_semantic_values_json(res.config, action_name);
        res.semantic_hash = sha256_hex_lower(res.canonical_actual_values_json);
        return res;
    }

    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return reject("CONFIG_INVALID_JSON",
                      parsed.ok() ? "custom_action_param 必须为 JSON 对象" : ("JSON 解析失败: " + parsed.error));
    }
    const JsonValue& obj = parsed.value;

    // 先解析 _petit_stamp，确保即便后续字段校验拒收也能把 sessionId/taskInstanceId/sequence 回传给 Kotlin。
    if (const JsonValue* stamp_v = obj.find("_petit_stamp"); stamp_v != nullptr) {
        if (!stamp_v->is_object()) return reject("CONFIG_TYPE_MISMATCH", "_petit_stamp 必须为 JSON 对象");
        res.stamp.present = true;
        if (const auto sv = read_stamp_int_field(*stamp_v, "schemaVersion", "schema_version"); sv.has_value()) {
            res.stamp.schema_version = *sv;
        }
        res.stamp.session_id = read_stamp_str_field(*stamp_v, "sessionId", "session_id");
        res.stamp.task_instance_id = read_stamp_str_field(*stamp_v, "taskInstanceId", "task_instance_id");
        res.stamp.task_name = read_stamp_str_field(*stamp_v, "taskName", "task_name");
        res.stamp.entry_node = read_stamp_str_field(*stamp_v, "entryNode", "entry_node");
        res.stamp.action = read_stamp_str_field(*stamp_v, "action", "action");
        if (const auto seq = read_stamp_int_field(*stamp_v, "sequence", "sequence"); seq.has_value()) {
            res.stamp.sequence = *seq;
        }
        res.stamp.config_hash = read_stamp_str_field(*stamp_v, "configHash", "config_hash");
        res.stamp.semantic_hash = read_stamp_str_field(*stamp_v, "semanticHash", "semantic_hash");
        const JsonValue* req_po = stamp_v->find("requirePatrolOnly");
        if (!req_po) req_po = stamp_v->find("require_patrol_only");
        if (req_po != nullptr) {
            if (!req_po->is_bool()) return reject("CONFIG_TYPE_MISMATCH", "_petit_stamp.requirePatrolOnly 必须为布尔值");
            res.stamp.require_patrol_only = req_po->as_bool();
        }
    }

    if (!parse_patrol_config_fields(obj, res.config, /*strict=*/true, res.reject_code, res.reject_reason)) {
        return reject(res.reject_code, res.reject_reason);
    }

    res.canonical_actual_values_json = format_patrol_semantic_values_json(res.config, action_name);
    res.semantic_hash = sha256_hex_lower(res.canonical_actual_values_json);

    if (res.stamp.require_patrol_only.value_or(false) && !res.config.patrol_only) {
        return reject("CONFIG_PATROL_ONLY_VIOLATION",
                      "当前任务要求纯巡逻模式（patrol_only=true），拒绝在首次触控前运行 patrol_only=false");
    }
    if (!res.stamp.semantic_hash.empty() && res.stamp.semantic_hash != res.semantic_hash) {
        return reject("CONFIG_SEMANTIC_HASH_MISMATCH",
                      "C++ 实际解析语义哈希与下发期望不一致: expected=" + res.stamp.semantic_hash +
                          ", actual=" + res.semantic_hash);
    }
    return res;
}

std::optional<std::string> format_patrol_config_ack_v2_line(const PatrolConfigValidationResult& validation,
                                                            std::string_view action_name,
                                                            const PatrolConfigRuntimeMeta* runtime_meta) {
    if (!validation.stamp.present || validation.stamp.session_id.empty()) {
        return std::nullopt;
    }
    const std::string eff_action = !validation.stamp.action.empty()
                                       ? validation.stamp.action
                                       : (action_name.empty() ? std::string("PetitCoastalFishing")
                                                              : std::string(action_name));
    const std::string task_name = !validation.stamp.task_name.empty() ? validation.stamp.task_name : eff_action;

    JsonValue ack = JsonValue::object();
    ack.set("schemaVersion", 2);
    ack.set("sessionId", validation.stamp.session_id);
    ack.set("taskInstanceId", validation.stamp.task_instance_id);
    ack.set("taskName", task_name);
    ack.set("action", eff_action);
    ack.set("sequence", validation.stamp.sequence);
    ack.set("appliedConfigHash", validation.stamp.config_hash);
    ack.set("semanticHash", validation.semantic_hash);
    ack.set("ortAllowSpinningDisabled", petit::ort_allow_spinning_disabled());
    ack.set("accepted", validation.ok);
    ack.set("rejectCode", validation.reject_code);
    ack.set("rejectReason", validation.reject_reason);
    ack.set("actualValues", build_patrol_semantic_values_obj(validation.config, eff_action));

    std::string summary = eff_action + ":patrol_only=" + (validation.config.patrol_only ? "true" : "false") +
                          ",use_map=" + (validation.config.use_map ? "true" : "false") +
                          ",continuous_sprint=" + (validation.config.effective_continuous_sprint() ? "true" : "false") +
                          ",sprint_mode=" + patrol_sprint_mode_name(validation.config.effective_sprint_mode()) +
                          ",patrol_mode=" + validation.config.patrol_mode +
                          ",patrol_s=" + std::to_string(validation.config.effective_patrol_seconds()) +
                          ",use_onnx=" + (validation.config.use_onnx ? "true" : "false");
    if (runtime_meta != nullptr) {
        JsonValue rt = JsonValue::object();
        rt.set("coastal_seg_ready", runtime_meta->coastal_seg_ready);
        rt.set("contour_offset_px_720", runtime_meta->contour_offset_px_720);
        rt.set("touch_backend", runtime_meta->touch_backend);
        ack.set("runtimeMeta", std::move(rt));
        summary += ",coastal_seg_ready=" + std::string(runtime_meta->coastal_seg_ready ? "true" : "false") +
                   ",backend=" + runtime_meta->touch_backend;
    }
    ack.set("appliedSummary", summary);
    return std::string(common::kPrefixConfigAck) + ack.dump();
}

bool emit_patrol_config_ack_v2(const TaskContext& ctx,
                               const PatrolConfigValidationResult& validation,
                               std::string_view action_name,
                               const PatrolConfigRuntimeMeta* runtime_meta) {
    const auto line = format_patrol_config_ack_v2_line(validation, action_name, runtime_meta);
    if (!line.has_value()) {
        return false;
    }
    ctx.emit_log(*line);
    return true;
}


PatrolFishingResult run_coastal_fishing_from_json(TaskContext& ctx,
                                                  std::string_view json_text,
                                                  double default_offset,
                                                  std::string_view action_name,
                                                  const PatrolConfigRuntimeMeta* runtime_meta) {
    // S1 首次触控前本地校验：必须在任何截屏跳过点击、锁俯视角或摇杆推杆前完成并即时回执（零阻塞）。
    const PatrolConfigValidationResult validation =
        parse_and_validate_patrol_fishing_config(json_text, default_offset, action_name);
    (void)emit_patrol_config_ack_v2(ctx, validation, action_name, runtime_meta);
    if (!validation.ok) {
        if (ctx.touch != nullptr) {
            ctx.touch->release_all();
        }
        PatrolFishingResult rejected{};
        rejected.ok = false;
        rejected.error_code = validation.reject_code;
        rejected.message = validation.reject_reason;
        detail::emit_warn(ctx, "配置校验拒绝运行 [" + rejected.error_code + "]：" + rejected.message);
        return rejected;
    }
    return run_coastal_fishing(ctx, validation.config);
}

} // namespace petit
