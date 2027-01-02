#include "petit/six_pond.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>

#include "petit/common/input/input_guards.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/json_lite.hpp"
#include "../../task_internal.hpp"

namespace petit::six_pond {

namespace {

// 解析抛竿策略：默认 v040_adaptive，同时兼容历史策略名。
CastStrategy parse_six_pond_cast_strategy(std::string_view raw, std::string& out_raw_norm) {
    const std::string lower = common::to_lower_ascii(common::trim_ascii(raw));
    out_raw_norm = lower.empty() ? std::string("v040_adaptive") : lower;
    if (lower.empty()) {
        return CastStrategy::V040Adaptive;
    }
    if (lower == "predictive_flick") {
        return CastStrategy::FlickCast;
    }
    CastStrategy parsed = CastStrategy::V040Adaptive;
    if (try_parse_cast_strategy(lower, parsed, /*allow_normalize=*/true)) {
        return parsed;
    }
    return CastStrategy::V040Adaptive;
}

std::string normalize_target_quality(std::string_view raw) {
    const std::string lower = common::to_lower_ascii(common::trim_ascii(raw));
    if (lower == "gold_only" || lower == "gold_priority" || lower == "all") {
        return lower;
    }
    return "all";
}

} // namespace

int SixPondFishingConfig::effective_laps() const noexcept {
    if (route_only) {
        // 默认 1 圈；显式指定 laps > 0 时允许做多圈走线压测（如 5 圈 20 段）。
        return (laps > 0) ? std::clamp(laps, 1, 9999) : 1;
    }
    return std::clamp(laps, 0, 9999);
}

int SixPondFishingConfig::effective_max_catches() const noexcept {
    if (route_only) {
        return 0;
    }
    const int raw = custom_stop ? custom_target_catches : max_catches;
    return std::clamp(raw, 0, 500);
}

double SixPondFishingConfig::effective_max_duration_s() const noexcept {
    if (route_only) {
        // 多圈走线压测按圈数动态放宽安全保护上限（单圈 300s，最高 900s）。
        return std::clamp(static_cast<double>(effective_laps()) * 120.0, 300.0, 900.0);
    }
    if (custom_stop && custom_max_duration_minutes > 0.0) {
        return std::clamp(custom_max_duration_minutes, 0.5, 1440.0) * 60.0;
    }
    return 86400.0;
}

SixPondFishingConfig SixPondFishingConfig::from_json(std::string_view json_text) {
    SixPondFishingConfig cfg{};
    if (common::is_whitespace_only(json_text)) {
        return cfg;
    }
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.error = parsed.ok() ? "配置 JSON 必须为对象" : parsed.error;
        return cfg;
    }
    const JsonValue& o = parsed.value;
    auto read_int = [&](std::string_view key, int fallback, int lo, int hi) -> int {
        const JsonValue* v = o.find(key);
        if (v == nullptr) return fallback;
        if (v->is_number()) return std::clamp(v->as_int(fallback), lo, hi);
        if (v->is_string()) {
            if (const auto n = common::parse_int(common::trim_ascii(v->as_string())); n.has_value()) {
                return std::clamp(*n, lo, hi);
            }
        }
        return fallback;
    };
    auto read_double = [&](std::string_view key, double fallback, double lo, double hi) -> double {
        const JsonValue* v = o.find(key);
        if (v == nullptr) return fallback;
        if (v->is_number()) {
            const double d = v->as_double(fallback);
            return std::isfinite(d) ? std::clamp(d, lo, hi) : fallback;
        }
        return fallback;
    };
    auto read_bool = [&](std::string_view key, bool fallback) -> bool {
        const JsonValue* v = o.find(key);
        if (v == nullptr) return fallback;
        if (v->is_bool()) return v->as_bool(fallback);
        if (v->is_number()) return v->as_int(fallback ? 1 : 0) != 0;
        return fallback;
    };

    cfg.laps = read_int("laps", cfg.laps, 0, 9999);
    cfg.max_catches = read_int("max_catches", cfg.max_catches, 0, 500);
    cfg.custom_stop = read_bool("custom_stop", cfg.custom_stop);
    cfg.custom_target_catches = read_int("custom_target_catches", cfg.custom_target_catches, 0, 500);
    cfg.custom_max_duration_minutes =
        read_double("custom_max_duration_minutes", cfg.custom_max_duration_minutes, 0.0, 1440.0);
    cfg.route_only = read_bool("route_only", cfg.route_only);
    cfg.auto_eat = read_bool("auto_eat", cfg.auto_eat);
    cfg.auto_refill_food_bag = read_bool("auto_refill_food_bag", cfg.auto_refill_food_bag);
    cfg.travel_food = read_bool("travel_food", cfg.travel_food);
    cfg.six_pond_turbo_v4 = read_bool("six_pond_turbo_v4", cfg.six_pond_turbo_v4);
    if (const JsonValue* aj = o.find("six_pond_aim_judgements"); aj != nullptr) {
        int parsed = cfg.six_pond_aim_judgements;
        if (aj->is_number()) {
            parsed = aj->as_int(cfg.six_pond_aim_judgements);
        } else if (aj->is_string()) {
            const std::string& raw = aj->as_string();
            if (raw == "auto" || raw == "0") {
                parsed = 0;
            } else if (raw == "2") {
                parsed = 2;
            } else if (raw == "3") {
                parsed = 3;
            } else if (raw == "4") {
                parsed = 4;
            }
        }
        if (parsed == 0 || parsed == 2 || parsed == 3 || parsed == 4) {
            cfg.six_pond_aim_judgements = parsed;
        }
    }
    if (const JsonValue* cs = o.find("cast_strategy"); cs != nullptr && cs->is_string()) {
        cfg.cast_strategy = parse_six_pond_cast_strategy(cs->as_string(), cfg.raw_cast_strategy);
    }
    if (const JsonValue* tq = o.find("target_quality"); tq != nullptr && tq->is_string()) {
        cfg.target_quality = normalize_target_quality(tq->as_string());
    }
    cfg.fast_aim = read_bool("fast_aim", cfg.fast_aim);
    cfg.fast_bite = read_bool("fast_bite", cfg.fast_bite);
    cfg.use_onnx = read_bool("use_onnx", cfg.use_onnx);
    cfg.use_knock_audio = read_bool("use_knock_audio", cfg.use_knock_audio);
    cfg.gentle_redline = read_bool("gentle_redline", cfg.gentle_redline);
    cfg.ocr_catch_name = read_bool("ocr_catch_name", cfg.ocr_catch_name);
    cfg.enable_sprint = read_bool("enable_sprint", cfg.enable_sprint);
    cfg.bite_timeout_s = read_double("bite_timeout_s", cfg.bite_timeout_s, 8.0, 40.0);
    cfg.reel_timeout_s = read_double("reel_timeout_s", cfg.reel_timeout_s, 15.0, 120.0);
    cfg.no_catch_notify = read_bool("no_catch_notify", cfg.no_catch_notify);
    cfg.auto_accept_visit = read_bool("auto_accept_visit", cfg.auto_accept_visit);
    if (const JsonValue* vw = o.find("visit_whitelist"); vw != nullptr && vw->is_string()) {
        cfg.visit_whitelist = vw->as_string();
    }
    cfg.auto_claim_footprints = read_bool("auto_claim_footprints", cfg.auto_claim_footprints);
    parse_footprints_schedule_json(o, cfg.footprints_schedule);
    cfg.radiant_screenshot.enabled = read_bool("auto_radiant_screenshot", cfg.radiant_screenshot.enabled);
    if (const JsonValue* rdir = o.find("radiant_screenshot_dir"); rdir != nullptr && rdir->is_string()) {
        const std::string& raw_dir = rdir->as_string();
        if (is_safe_radiant_screenshot_dir_spec(raw_dir)) {
            cfg.radiant_screenshot.dir = raw_dir;
        }
    }
    cfg.radiant_screenshot.mask_uid = read_bool("radiant_screenshot_mask_uid", cfg.radiant_screenshot.mask_uid);
    cfg.six_debug = read_bool("six_debug", cfg.six_debug);
    cfg.max_stalled_retries = read_int("max_stalled_retries", cfg.max_stalled_retries, 1, 20);
    if (const JsonValue* epoch = o.find("now_epoch_sec_override"); epoch != nullptr && epoch->is_number()) {
        cfg.now_epoch_sec_override = epoch->as_int64(0);
    }
    return cfg;
}

} // namespace petit::six_pond
