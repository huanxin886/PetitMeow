#include "petit/six_pond.hpp"
#include "six_pond_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "petit/cast_calibration.hpp"
#include "petit/common/input/input_guards.hpp"
#include "petit/common/io/atomic_file.hpp"
#include "petit/common/math/stats.hpp"
#include "petit/common/runtime/op_span.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/json_lite.hpp"
#include "petit/virtual_joystick.hpp"
#include "../../task_internal.hpp"
#include "../core/fishing_core.hpp"

namespace petit::six_pond {

namespace {

constexpr double kYShapePrior = -0.55;
constexpr double kXCouplingPrior = 0.5;
constexpr double kMinDefaultGain = 1.0 / 3.2;

bool is_finite_in_range(double v, double lo, double hi) noexcept {
    return std::isfinite(v) && v >= lo && v <= hi;
}

bool is_valid_hex12(std::string_view s) noexcept {
    if (s.size() != 12u) {
        return false;
    }
    for (char c : s) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!ok) {
            return false;
        }
    }
    return true;
}

std::string generate_hex12_token() {
    std::random_device rd;
    std::mt19937_64 rng((static_cast<std::uint64_t>(rd()) << 32) ^ static_cast<std::uint64_t>(rd()));
    const std::uint64_t v = rng() & 0x0000FFFFFFFFFFFFULL;
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%012llx", static_cast<unsigned long long>(v));
    return std::string(buf, 12u);
}

bool read_exact_number(const JsonValue& obj, std::string_view key, double& out) noexcept {
    const JsonValue* v = obj.find(key);
    if (v == nullptr || !v->is_number()) {
        return false;
    }
    const double d = v->as_double(std::numeric_limits<double>::quiet_NaN());
    if (!std::isfinite(d)) {
        return false;
    }
    out = d;
    return true;
}

bool parse_axis_json(const JsonValue& obj, bool vertical, SixPondFlickAxis& out) {
    if (!obj.is_object()) {
        return false;
    }
    // 严格校验必须具备 9 个标准键（对齐上游 Axis.decode），避免字段缺失或类型污染
    if (obj.as_object().size() != 9u) {
        return false;
    }
    double accepted_d = 0.0;
    if (!read_exact_number(obj, "weight", out.weight) ||
        !read_exact_number(obj, "weight_sq", out.weight_sq) ||
        !read_exact_number(obj, "az", out.az) ||
        !read_exact_number(obj, "azz", out.azz) ||
        !read_exact_number(obj, "b", out.b) ||
        !read_exact_number(obj, "bz", out.bz) ||
        !read_exact_number(obj, "residual_scale", out.residual_scale) ||
        !read_exact_number(obj, "accepted_casts", accepted_d) ||
        !read_exact_number(obj, "x_second", out.x_second)) {
        return false;
    }
    if (std::floor(accepted_d) != accepted_d || accepted_d < 1.0 || accepted_d > 1e9) {
        return false;
    }
    out.accepted_casts = static_cast<int>(accepted_d);
    return out.validate(vertical);
}

bool parse_pool_scale_json(const JsonValue& obj, SixPondPoolScale& out) {
    if (!obj.is_object()) {
        return false;
    }
    if (!read_exact_number(obj, "x", out.x) || !read_exact_number(obj, "y", out.y)) {
        return false;
    }
    const JsonValue* id_v = obj.find("id");
    if (id_v == nullptr || !id_v->is_string()) {
        return false;
    }
    out.id = id_v->as_string();
    return out.valid();
}

JsonValue pool_scale_to_json(const SixPondPoolScale& entry) {
    JsonValue o = JsonValue::object();
    o.set("x", entry.x);
    o.set("y", entry.y);
    o.set("id", entry.id);
    return o;
}

bool path_contains_forbidden_chars(const std::filesystem::path& p) {
    const std::string s = p.string();
    for (unsigned char c : s) {
        if (c == 0u || c < 0x20u) {
            return true;
        }
    }
    return false;
}

// 逐级检查目标路径（从 allowed_root 开始沿相对分量向下）是否存在任何符号链接或 Windows NTFS reparse point/junction。
bool has_any_symlink_in_chain(const std::filesystem::path& root,
                              const std::filesystem::path& target,
                              std::string* reason_out) {
    if (is_reparse_or_symlink_path(root)) {
        if (reason_out != nullptr) *reason_out = "allowed_root_is_symlink";
        return true;
    }
    const auto rel = target.lexically_relative(root);
    if (rel.empty()) {
        return false;
    }
    std::filesystem::path cur = root;
    for (const auto& part : rel) {
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (reason_out != nullptr) *reason_out = "path_traversal_dotdot";
            return true;
        }
        cur /= part;
        if (is_reparse_or_symlink_path(cur)) {
            if (reason_out != nullptr) *reason_out = "symlink_component_detected";
            return true;
        }
    }
    return false;
}

std::string format_double_fixed(double v, int prec) {
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(prec) << v;
    return oss.str();
}

// 解析抛竿策略：默认 v040_adaptive，同时兼容上游 #1608 的 predictive_flick / flick_cast / center_recheck / adaptive_flick。
CastStrategy parse_six_pond_cast_strategy(std::string_view raw, std::string& out_raw_norm) {
    const std::string lower = common::to_lower_ascii(common::trim_ascii(raw));
    out_raw_norm = lower.empty() ? std::string("v040_adaptive") : lower;
    if (lower.empty()) {
        return CastStrategy::V040Adaptive;
    }
    if (lower == "predictive_flick") {
        // 上游默认预判快瞄语义映射到本仓直推快瞄策略，并由六池会话启用分池标定响应表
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

// 从给定帧检测落点圈（兼容原生模板/AI 识别与残缺红圈兜底，返回 720p 归一化坐标）。
std::optional<BobberHit> detect_reticle_720(TaskContext& ctx,
                                            const ImageView& raw_frame,
                                            const ImageView& norm_720,
                                            const internal::SixPondAiModels& ai,
                                            bool use_onnx) {
    if (ctx.mapper == nullptr || raw_frame.empty()) {
        return std::nullopt;
    }
    const double sx = static_cast<double>(kRefWidth) / std::max(1.0, static_cast<double>(raw_frame.width()));
    const double sy = static_cast<double>(kRefHeight) / std::max(1.0, static_cast<double>(raw_frame.height()));
    if (ctx.vision != nullptr && ctx.vision->bobber.has_templates()) {
        BobberHit hit = ctx.vision->bobber.detect(raw_frame, *ctx.mapper, std::nullopt, ai.reticle_cls, use_onnx);
        if (hit.state != BobberState::None) {
            hit.center.x = static_cast<int>(std::lround(static_cast<double>(hit.center.x) * sx));
            hit.center.y = static_cast<int>(std::lround(static_cast<double>(hit.center.y) * sy));
            return hit;
        }
        if (auto red = BobberDetector::detect_red_land_ring(raw_frame, *ctx.mapper, ai.reticle_cls);
            red.has_value()) {
            red->center.x = static_cast<int>(std::lround(static_cast<double>(red->center.x) * sx));
            red->center.y = static_cast<int>(std::lround(static_cast<double>(red->center.y) * sy));
            return red;
        }
    }
    if (!ctx.hud_probe || !ctx.hud_probe->is_idle_hud(raw_frame, *ctx.mapper)) {
        if (auto partial = detect_partial_red_reticle(norm_720, 1.0, ai.reticle_cls); partial.has_value()) {
            return partial;
        }
    }
    return std::nullopt;
}

} // namespace

// ============================================================================
// 1. 模式与配置解析
// ============================================================================

const char* calibrate_mode_to_string(SixPondCalibrateMode mode) noexcept {
    switch (mode) {
    case SixPondCalibrateMode::AutoAll: return "auto_all";
    case SixPondCalibrateMode::Both: return "both";
    case SixPondCalibrateMode::Camera: return "camera";
    case SixPondCalibrateMode::Aim: return "aim";
    case SixPondCalibrateMode::Pool1: return "pool1";
    case SixPondCalibrateMode::Pool2: return "pool2";
    case SixPondCalibrateMode::Pool3: return "pool3";
    }
    return "auto_all";
}

std::optional<SixPondCalibrateMode> parse_calibrate_mode(std::string_view raw) noexcept {
    const std::string lower = common::to_lower_ascii(common::trim_ascii(raw));
    if (lower.empty() || lower == "auto_all") return SixPondCalibrateMode::AutoAll;
    if (lower == "both") return SixPondCalibrateMode::Both;
    if (lower == "camera") return SixPondCalibrateMode::Camera;
    if (lower == "aim") return SixPondCalibrateMode::Aim;
    if (lower == "pool1") return SixPondCalibrateMode::Pool1;
    if (lower == "pool2") return SixPondCalibrateMode::Pool2;
    if (lower == "pool3") return SixPondCalibrateMode::Pool3;
    return std::nullopt;
}

std::vector<int> usable_calibration_pools(SixPondCalibrateMode mode,
                                          const SixPondStation& station,
                                          std::string* err_out) {
    if (err_out != nullptr) err_out->clear();
    const std::vector<int> visible = station.is_double() ? std::vector<int>{3, 2} : std::vector<int>{1};
    switch (mode) {
    case SixPondCalibrateMode::AutoAll:
        if (station.name != "a1") {
            if (err_out != nullptr) *err_out = "一键校准请从 a1 双池钓位开始，正对双池分界";
            return {};
        }
        return {3, 2, 1};
    case SixPondCalibrateMode::Camera:
        return {};
    case SixPondCalibrateMode::Both:
    case SixPondCalibrateMode::Aim:
        return visible;
    case SixPondCalibrateMode::Pool1:
    case SixPondCalibrateMode::Pool2:
    case SixPondCalibrateMode::Pool3: {
        const int target = (mode == SixPondCalibrateMode::Pool1)
                               ? 1
                               : ((mode == SixPondCalibrateMode::Pool2) ? 2 : 3);
        if (std::find(visible.begin(), visible.end(), target) == visible.end()) {
            if (err_out != nullptr) {
                const char* place = (target == 1) ? "a2 或 b2，正对高处单池" : "a1 或 b1，正对双池分界";
                *err_out = "校准 " + std::to_string(target) + " 号池请站在 " + place;
            }
            return {};
        }
        return {target};
    }
    }
    return {};
}

int SixPondFishingConfig::effective_laps() const noexcept {
    if (route_only) {
        return 1;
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
        return 300.0; // 单圈寻路保护上限 5 分钟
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

SixPondCalibrateConfig SixPondCalibrateConfig::from_json(std::string_view json_text) {
    SixPondCalibrateConfig cfg{};
    if (common::is_whitespace_only(json_text)) {
        return cfg;
    }
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        cfg.error = parsed.ok() ? "校准配置 JSON 必须为对象" : parsed.error;
        return cfg;
    }
    const JsonValue& o = parsed.value;
    const JsonValue* mv = o.find("calibration");
    if (mv == nullptr) mv = o.find("mode");
    if (mv != nullptr && mv->is_string()) {
        const auto m = parse_calibrate_mode(mv->as_string());
        if (!m.has_value()) {
            cfg.error = "未知校准模式：" + mv->as_string();
        } else {
            cfg.mode = *m;
        }
    }
    if (const JsonValue* dbg = o.find("six_debug"); dbg != nullptr && dbg->is_bool()) {
        cfg.six_debug = dbg->as_bool(false);
    }
    if (const JsonValue* uo = o.find("use_onnx"); uo != nullptr && uo->is_bool()) {
        cfg.use_onnx = uo->as_bool(true);
    }
    return cfg;
}

// ============================================================================
// 2. 分池标定种子模型与数学校验
// ============================================================================

double SixPondFlickAxis::effective_samples() const noexcept {
    return (weight_sq > 0.0) ? ((weight * weight) / weight_sq) : 0.0;
}

double SixPondFlickAxis::coupling() const noexcept {
    if (x_second <= 0.0 || weight <= 0.0 || accepted_casts < 1) {
        return kXCouplingPrior;
    }
    const double mean = az / weight;
    const double spread = std::max(0.0, azz - mean * az);
    const double prior = x_second / (12.0 * static_cast<double>(accepted_casts));
    const double denom = spread + prior;
    if (!(denom > 0.0)) {
        return kXCouplingPrior;
    }
    const double delta = (bz - mean * b - kXCouplingPrior * spread) / denom;
    return std::clamp(kXCouplingPrior + delta, -0.5, 2.5);
}

std::pair<double, double> SixPondFlickAxis::predict(double z) const noexcept {
    if (!(weight > 0.0) || accepted_casts < 1) {
        return {kMinDefaultGain, std::numeric_limits<double>::infinity()};
    }
    const double mean = az / weight;
    const double center = b / weight;
    const double spread = std::max(0.0, azz - mean * az);
    if (x_second > 0.0) {
        const double bx = center - coupling() * mean;
        const double prior = x_second / (12.0 * static_cast<double>(accepted_casts));
        const double leverage = (mean * mean) / std::max(1e-12, spread + prior);
        const double unc = residual_scale * std::sqrt(std::max(0.0, 1.0 / weight + leverage));
        return {bx, unc};
    }
    const double dz = z - mean;
    const double unit = weight / static_cast<double>(accepted_casts);
    const double information = spread + unit / 12.0;
    const double leverage = (unit * dz * dz) / std::max(1e-12, information);
    const double prior_slope = kYShapePrior * center / (1.0 + kYShapePrior * mean);
    const double slope = (bz - mean * b + (unit / 12.0) * prior_slope) / std::max(1e-12, information);
    const double response = center + slope * dz / std::sqrt(1.0 + std::max(0.0, leverage));
    const double unc = residual_scale * std::sqrt(std::max(0.0, 1.0 / weight + std::max(0.0, leverage)));
    return {(response > 0.0) ? response : center, unc};
}

double SixPondFlickAxis::gain(double z) const noexcept {
    const double pred = predict(z).first;
    if (!std::isfinite(pred) || pred <= 1e-9) {
        return 3.2;
    }
    return 1.0 / pred;
}

SixPondFlickAxis SixPondFlickAxis::scaled_by(double scale) const noexcept {
    SixPondFlickAxis out = *this;
    if (!std::isfinite(scale) || scale <= 1e-6) {
        return out;
    }
    out.b /= scale;
    out.bz /= scale;
    out.residual_scale /= scale;
    if (out.x_second > 0.0) {
        out.az /= scale;
        out.azz /= (scale * scale);
        out.bz /= scale;
        out.x_second /= (scale * scale);
    }
    return out;
}

bool SixPondFlickAxis::validate(bool vertical) const noexcept {
    if (!std::isfinite(weight) || !std::isfinite(weight_sq) || !std::isfinite(az) ||
        !std::isfinite(azz) || !std::isfinite(b) || !std::isfinite(bz) ||
        !std::isfinite(residual_scale) || !std::isfinite(x_second)) {
        return false;
    }
    const double eff = effective_samples();
    if (accepted_casts < 1 || !(weight > 0.0) || weight > static_cast<double>(accepted_casts) ||
        !(weight_sq > 0.0) || weight_sq > weight ||
        eff < 1.0 - 1e-10 || eff > static_cast<double>(accepted_casts) * (1.0 + 1e-10) ||
        azz < 0.0 || (az * az) > weight * azz * (1.0 + 1e-12) || residual_scale <= 0.0) {
        return false;
    }
    if (vertical) {
        if (x_second != 0.0 || azz > weight / 4.0 || b <= 0.0 || std::abs(bz) > b * (0.5 + 1e-12)) {
            return false;
        }
    } else {
        const double spread = azz - (az * az) / weight;
        const double variance = x_second - (b * b) / weight;
        const double cov = bz - (az * b) / weight;
        if (x_second <= 0.0 ||
            !std::isfinite(spread) || !std::isfinite(variance) || !std::isfinite(cov) ||
            !std::isfinite(azz * x_second) ||
            variance < -1e-12 * x_second ||
            (cov * cov) > std::max(0.0, spread * variance) + 1e-12 * azz * x_second ||
            predict(0.0).first <= 0.0) {
            return false;
        }
    }
    if (std::abs(az * az - weight * azz) <= 1e-12 * std::max(1.0, std::abs(weight * azz))) {
        const double expected_bz = b * (az / weight);
        if (std::abs(bz - expected_bz) > 1e-10 * std::max(std::abs(bz), std::abs(expected_bz)) + 1e-14 * std::abs(b)) {
            return false;
        }
    }
    for (double z : {-0.5, 0.0, 0.5}) {
        const auto [pred, err] = predict(z);
        if (!std::isfinite(pred) || !std::isfinite(err) || pred <= 0.0 ||
            !std::isfinite(1.0 / pred) || !std::isfinite(1280.0 * pred) || !std::isfinite(1280.0 / pred)) {
            return false;
        }
    }
    return true;
}

bool SixPondFlickSeed::validate() const noexcept {
    return version == 5 &&
           observer == "fish_relative_v1" &&
           model == "response_affine_xy_v1" &&
           mode == "pond" &&
           content_width == kRefWidth &&
           content_height == kRefHeight &&
           x.validate(/*vertical=*/false) &&
           y.validate(/*vertical=*/true);
}

SixPondFlickSeed SixPondFlickSeed::scaled_by(double scale_x, double scale_y) const noexcept {
    SixPondFlickSeed out = *this;
    out.x = x.scaled_by(scale_x);
    out.y = y.scaled_by(scale_y);
    return out;
}

Result<SixPondFlickSeed> SixPondFlickSeed::from_json(std::string_view json_text) {
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return Result<SixPondFlickSeed>::failure("标定种子 JSON 解析失败");
    }
    const JsonValue& o = parsed.value;
    SixPondFlickSeed seed{};
    const JsonValue* ver = o.find("version");
    const JsonValue* obs = o.find("observer");
    const JsonValue* mod = o.find("model");
    const JsonValue* md = o.find("mode");
    const JsonValue* cs = o.find("content_size");
    const JsonValue* xv = o.find("x");
    const JsonValue* yv = o.find("y");
    if (ver == nullptr || !ver->is_number() || obs == nullptr || !obs->is_string() ||
        mod == nullptr || !mod->is_string() || md == nullptr || !md->is_string() ||
        cs == nullptr || !cs->is_array() || cs->as_array().size() != 2u ||
        xv == nullptr || yv == nullptr) {
        return Result<SixPondFlickSeed>::failure("标定种子缺少必需字段");
    }
    seed.version = ver->as_int(0);
    seed.observer = obs->as_string();
    seed.model = mod->as_string();
    seed.mode = md->as_string();
    seed.content_width = cs->as_array()[0].as_int(0);
    seed.content_height = cs->as_array()[1].as_int(0);
    if (!parse_axis_json(*xv, /*vertical=*/false, seed.x) ||
        !parse_axis_json(*yv, /*vertical=*/true, seed.y) ||
        !seed.validate()) {
        return Result<SixPondFlickSeed>::failure("标定种子数值或半正定校验未通过");
    }
    return Result<SixPondFlickSeed>::success(std::move(seed));
}

// ============================================================================
// 3. 设备剖面校验与路径防穿越/防符号链接安全持久化
// ============================================================================

bool SixPondPoolScale::valid() const noexcept {
    return is_finite_in_range(x, kMinValidScale, kMaxValidScale) &&
           is_finite_in_range(y, kMinValidScale, kMaxValidScale) &&
           is_valid_hex12(id);
}

bool SixPondDeviceProfile::valid_for(int expected_w, int expected_h) const noexcept {
    if (version != 2 || width != expected_w || height != expected_h || width <= 0 || height <= 0) {
        return false;
    }
    if (ppd.has_value() && !is_finite_in_range(*ppd, kMinValidPpd, kMaxValidPpd)) {
        return false;
    }
    if (legacy.has_value() && !legacy->valid()) {
        return false;
    }
    for (const auto& [num, entry] : pools) {
        if (num < 1 || num > 3 || !entry.valid()) {
            return false;
        }
    }
    return ppd.has_value() || legacy.has_value() || !pools.empty();
}

std::optional<SixPondPoolScale> SixPondDeviceProfile::entry_for_pool(int pool_number) const {
    if (const auto it = pools.find(pool_number); it != pools.end() && it->second.valid()) {
        return it->second;
    }
    if (legacy.has_value() && legacy->valid()) {
        return legacy;
    }
    return std::nullopt;
}

std::pair<double, double> SixPondDeviceProfile::scales_for_pool(int pool_number) const noexcept {
    if (const auto it = pools.find(pool_number); it != pools.end() && it->second.valid()) {
        return {it->second.x, it->second.y};
    }
    if (legacy.has_value() && legacy->valid()) {
        return {legacy->x, legacy->y};
    }
    return {1.0, 1.0};
}

std::string SixPondDeviceProfile::to_json() const {
    JsonValue root = JsonValue::object();
    root.set("version", 2);
    JsonValue sz = JsonValue::array();
    sz.push_back(width);
    sz.push_back(height);
    root.set("size", std::move(sz));
    if (ppd.has_value()) {
        root.set("ppd", *ppd);
    }
    if (legacy.has_value()) {
        root.set("legacy", pool_scale_to_json(*legacy));
    }
    JsonValue pools_obj = JsonValue::object();
    for (const auto& [num, entry] : pools) {
        pools_obj.set(std::to_string(num), pool_scale_to_json(entry));
    }
    root.set("pools", std::move(pools_obj));
    return root.dump();
}

Result<SixPondDeviceProfile> SixPondDeviceProfile::from_json(std::string_view json_text,
                                                             int expected_w,
                                                             int expected_h) {
    const auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return Result<SixPondDeviceProfile>::failure("校准剖面 JSON 解析失败");
    }
    const JsonValue& o = parsed.value;
    const JsonValue* ver = o.find("version");
    const JsonValue* sz = o.find("size");
    if (ver == nullptr || !ver->is_number() || sz == nullptr || !sz->is_array() || sz->as_array().size() != 2u) {
        return Result<SixPondDeviceProfile>::failure("校准剖面缺少版本或分辨率字段");
    }
    const double ver_d = ver->as_double(-1.0);
    if (std::floor(ver_d) != ver_d) {
        return Result<SixPondDeviceProfile>::failure("校准剖面版本号非整数");
    }
    const int v_int = static_cast<int>(ver_d);
    const int w = sz->as_array()[0].as_int(-1);
    const int h = sz->as_array()[1].as_int(-1);
    if (w != expected_w || h != expected_h) {
        return Result<SixPondDeviceProfile>::failure("校准剖面分辨率不匹配");
    }

    SixPondDeviceProfile prof{};
    prof.version = 2;
    prof.width = w;
    prof.height = h;
    if (const JsonValue* ppdv = o.find("ppd"); ppdv != nullptr) {
        double val = 0.0;
        if (!read_exact_number(o, "ppd", val) || !is_finite_in_range(val, kMinValidPpd, kMaxValidPpd)) {
            return Result<SixPondDeviceProfile>::failure("校准剖面 ppd 越界或非有限数");
        }
        prof.ppd = val;
    }

    if (v_int == 1) {
        if (o.contains("x") || o.contains("y") || o.contains("id")) {
            SixPondPoolScale leg{};
            if (!parse_pool_scale_json(o, leg)) {
                return Result<SixPondDeviceProfile>::failure("校准剖面 v1 抛竿系数非法");
            }
            prof.legacy = std::move(leg);
        }
    } else if (v_int == 2) {
        if (const JsonValue* legv = o.find("legacy"); legv != nullptr) {
            SixPondPoolScale leg{};
            if (!parse_pool_scale_json(*legv, leg)) {
                return Result<SixPondDeviceProfile>::failure("校准剖面 legacy 系数非法");
            }
            prof.legacy = std::move(leg);
        }
        const JsonValue* pv = o.find("pools");
        if (pv == nullptr || !pv->is_object()) {
            return Result<SixPondDeviceProfile>::failure("校准剖面 pools 字段缺失");
        }
        for (const auto& [k, val] : pv->as_object()) {
            if (k != "1" && k != "2" && k != "3") {
                return Result<SixPondDeviceProfile>::failure("校准剖面包含非法池号键");
            }
            SixPondPoolScale entry{};
            if (!parse_pool_scale_json(val, entry)) {
                return Result<SixPondDeviceProfile>::failure("校准剖面分池系数非法");
            }
            prof.pools[k[0] - '0'] = std::move(entry);
        }
    } else {
        return Result<SixPondDeviceProfile>::failure("不支持的校准剖面版本");
    }

    if (!prof.valid_for(expected_w, expected_h)) {
        return Result<SixPondDeviceProfile>::failure("校准剖面无有效标定项");
    }
    return Result<SixPondDeviceProfile>::success(std::move(prof));
}

bool is_safe_profile_write_path(const std::filesystem::path& allowed_root,
                                const std::filesystem::path& candidate_path,
                                std::string* reason_out) {
    if (reason_out != nullptr) reason_out->clear();
    if (allowed_root.empty() || candidate_path.empty()) {
        if (reason_out != nullptr) *reason_out = "empty_path";
        return false;
    }
    if (path_contains_forbidden_chars(allowed_root) || path_contains_forbidden_chars(candidate_path)) {
        if (reason_out != nullptr) *reason_out = "control_char_in_path";
        return false;
    }
    // 原始路径中显式含 ".." 一律直接拒绝，不依赖后续 normalize 静默吞掉穿越段
    for (const auto& part : candidate_path) {
        if (part == "..") {
            if (reason_out != nullptr) *reason_out = "dotdot_segment_forbidden";
            return false;
        }
    }

    std::error_code ec;
    const auto root_abs = std::filesystem::absolute(allowed_root, ec);
    if (ec) {
        if (reason_out != nullptr) *reason_out = "root_absolute_failed";
        return false;
    }
    const auto cand_abs = std::filesystem::absolute(candidate_path, ec);
    if (ec) {
        if (reason_out != nullptr) *reason_out = "candidate_absolute_failed";
        return false;
    }

    // 逐分量判定目标是否严格位于 allowed_root 词法子树内（先于 symlink 检查，给出精确越界归因）
    const auto root_lex = root_abs.lexically_normal();
    const auto cand_lex = cand_abs.lexically_normal();
    {
        auto rit = root_lex.begin();
        auto cit = cand_lex.begin();
        for (; rit != root_lex.end(); ++rit, ++cit) {
            if (cit == cand_lex.end() || *rit != *cit) {
                if (reason_out != nullptr) *reason_out = "escapes_allowed_root";
                return false;
            }
        }
        if (cit == cand_lex.end()) {
            if (reason_out != nullptr) *reason_out = "candidate_equals_root";
            return false;
        }
    }

    // 先检查未解析前的链路符号链接（拦截指向子树外的 symlink 目录或文件）
    if (has_any_symlink_in_chain(root_lex, cand_lex, reason_out)) {
        return false;
    }

    const auto root_canon = std::filesystem::weakly_canonical(root_lex, ec);
    if (ec) {
        if (reason_out != nullptr) *reason_out = "root_canonical_failed";
        return false;
    }
    const auto cand_canon = std::filesystem::weakly_canonical(cand_lex, ec);
    if (ec) {
        if (reason_out != nullptr) *reason_out = "candidate_canonical_failed";
        return false;
    }

    // 逐路径分量比对前缀，彻底杜绝 /a/overrides 匹配 /a/overrides_evil 的前缀碰撞漏洞
    auto rit = root_canon.begin();
    auto cit = cand_canon.begin();
    for (; rit != root_canon.end(); ++rit, ++cit) {
        if (cit == cand_canon.end() || *rit != *cit) {
            if (reason_out != nullptr) *reason_out = "escapes_allowed_root";
            return false;
        }
    }
    if (cit == cand_canon.end()) {
        if (reason_out != nullptr) *reason_out = "candidate_equals_root";
        return false;
    }
    if (has_any_symlink_in_chain(root_canon, cand_canon, reason_out)) {
        return false;
    }
    return true;
}

SixPondCalibrationStore::SixPondCalibrationStore(const ResourceResolver* resolver,
                                                 std::filesystem::path writable_root_override)
    : resolver_(resolver), writable_root_(std::move(writable_root_override)) {
    if (writable_root_.empty() && resolver_ != nullptr && !resolver_->overrides_root().empty()) {
        writable_root_ = resolver_->overrides_root();
    }
}

std::string SixPondCalibrationStore::seed_relative_path(int pool_number) {
    if (pool_number < 1 || pool_number > 3) {
        return {};
    }
    return "six_pond/flick_v16_pool" + std::to_string(pool_number) + "_1280x720.json";
}

std::string SixPondCalibrationStore::profile_filename(int width, int height) {
    if (width <= 0 || height <= 0) {
        return {};
    }
    return "device_profile_" + std::to_string(width) + "x" + std::to_string(height) + ".json";
}

Result<SixPondFlickSeed> SixPondCalibrationStore::load_seed(int pool_number) const {
    const std::string rel = seed_relative_path(pool_number);
    if (rel.empty()) {
        return Result<SixPondFlickSeed>::failure("非法池号，仅支持 1/2/3");
    }
    if (resolver_ == nullptr) {
        return Result<SixPondFlickSeed>::failure("缺少 ResourceResolver，无法读取六池标定表");
    }
    const auto resolved = resolver_->resolve_data(rel);
    if (!resolved.has_value()) {
        return Result<SixPondFlickSeed>::failure("未找到六池标定表资产：" + rel);
    }
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(*resolved, ec);
    if (ec || is_reparse_or_symlink_path(*resolved) || !std::filesystem::is_regular_file(*resolved, ec)) {
        return Result<SixPondFlickSeed>::failure("六池标定表路径非法或为符号链接：" + rel);
    }
    std::ifstream ifs(*resolved, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<SixPondFlickSeed>::failure("无法打开六池标定表：" + rel);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    if (ifs.bad()) {
        return Result<SixPondFlickSeed>::failure("读取六池标定表 I/O 失败：" + rel);
    }
    return SixPondFlickSeed::from_json(oss.str());
}

std::optional<std::filesystem::path> SixPondCalibrationStore::resolve_profile_path(
    int width, int height, std::string* err_out) const {
    if (err_out != nullptr) err_out->clear();
    if (writable_root_.empty()) {
        if (err_out != nullptr) *err_out = "未配置可写 overrides 目录";
        return std::nullopt;
    }
    const std::string fname = profile_filename(width, height);
    if (fname.empty()) {
        if (err_out != nullptr) *err_out = "无效的画面分辨率";
        return std::nullopt;
    }
    const std::filesystem::path target = writable_root_ / "data" / "six_pond" / fname;
    std::string reason;
    if (!is_safe_profile_write_path(writable_root_, target, &reason)) {
        if (err_out != nullptr) *err_out = "校准写回路径安全校验失败（" + reason + "）";
        return std::nullopt;
    }
    return target;
}

std::optional<SixPondDeviceProfile> SixPondCalibrationStore::load_profile(int width, int height) const {
    if (width <= 0 || height <= 0) {
        return std::nullopt;
    }
    const std::string fname = profile_filename(width, height);
    std::vector<std::filesystem::path> candidates;
    if (const auto writable_path = resolve_profile_path(width, height); writable_path.has_value()) {
        candidates.push_back(*writable_path);
    }
    if (resolver_ != nullptr) {
        if (const auto res_p = resolver_->resolve_data("six_pond/" + fname); res_p.has_value()) {
            candidates.push_back(*res_p);
        }
    }
    for (const auto& p : candidates) {
        std::error_code ec;
        const auto st = std::filesystem::symlink_status(p, ec);
        if (ec || is_reparse_or_symlink_path(p) || !std::filesystem::is_regular_file(p, ec)) {
            continue;
        }
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs.is_open()) continue;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        if (ifs.bad()) continue;
        const auto parsed = SixPondDeviceProfile::from_json(oss.str(), width, height);
        if (parsed.ok()) {
            return parsed.value;
        }
    }
    return std::nullopt;
}

Result<bool> SixPondCalibrationStore::save_profile(const SixPondDeviceProfile& profile) const {
    if (!profile.valid_for(profile.width, profile.height)) {
        return Result<bool>::failure("请检查校准参数与分辨率，数据无效，原文件已保留");
    }
    std::string path_err;
    const auto target_opt = resolve_profile_path(profile.width, profile.height, &path_err);
    if (!target_opt.has_value()) {
        return Result<bool>::failure(path_err.empty() ? "无法解析安全的校准写入路径" : path_err);
    }
    const std::filesystem::path& target = *target_opt;
    std::error_code ec;
    std::filesystem::create_directories(target.parent_path(), ec);
    if (ec) {
        return Result<bool>::failure("创建校准目录失败：" + ec.message());
    }
    // 创建父目录后再次校验防 TOCTOU 符号链接替换
    std::string recheck_reason;
    if (!is_safe_profile_write_path(writable_root_, target, &recheck_reason)) {
        return Result<bool>::failure("校准目录安全复检失败（" + recheck_reason + "）");
    }

    const std::string payload = profile.to_json() + "\n";
    const std::filesystem::path tmp_path = common::make_unique_temp_path(target);
    common::TempFileGuard tmp_guard(tmp_path);
    std::string io_err;
    if (!common::write_temp_file(tmp_path, payload.data(), payload.size(),
                                 common::AtomicWriteMode::Durable, &io_err)) {
        return Result<bool>::failure("校准临时文件写入失败：" + io_err);
    }

    // 落盘前严格回读临时文件并比对核心数值，防止序列化损坏覆盖既有配置
    {
        std::ifstream ifs(tmp_path, std::ios::binary);
        if (!ifs.is_open()) {
            return Result<bool>::failure("校准文件回读校验失败，原文件已保留");
        }
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const auto check = SixPondDeviceProfile::from_json(oss.str(), profile.width, profile.height);
        if (!check.ok() ||
            check.value.ppd.has_value() != profile.ppd.has_value() ||
            check.value.pools.size() != profile.pools.size()) {
            return Result<bool>::failure("校准文件回读校验失败，原文件已保留");
        }
        if (profile.ppd.has_value() && std::abs(*check.value.ppd - *profile.ppd) > 1e-6) {
            return Result<bool>::failure("校准文件 ppd 回读不一致，原文件已保留");
        }
        for (const auto& [k, v] : profile.pools) {
            const auto it = check.value.pools.find(k);
            if (it == check.value.pools.end() || it->second.id != v.id ||
                std::abs(it->second.x - v.x) > 1e-6 || std::abs(it->second.y - v.y) > 1e-6) {
                return Result<bool>::failure("校准文件分池系数回读不一致，原文件已保留");
            }
        }
    }

    if (!common::atomic_replace_file(tmp_path, target, common::AtomicWriteMode::Durable, &io_err)) {
        return Result<bool>::failure("校准文件原子替换失败：" + io_err);
    }
    tmp_guard.commit();
    return Result<bool>::success(true);
}

// ============================================================================
// 4. 校准拟合纯函数
// ============================================================================

bool exceeds_calibration_step_limit(int dx, int dy) noexcept {
    return std::abs(dx) > kCalibrationMaxStepDx || std::abs(dy) > kCalibrationMaxStepDy;
}

ProbeCommand compute_probe_response(const SixPondFlickSeed& seed,
                                    Point reticle_720,
                                    Point target_720,
                                    double vertical_scale,
                                    std::pair<double, double> scales) noexcept {
    ProbeCommand cmd{};
    const double eff_v = (std::isfinite(vertical_scale) && vertical_scale > 0.25) ? vertical_scale : 1.0;
    const double z = plan_z(static_cast<double>(reticle_720.y), static_cast<double>(target_720.y),
                            static_cast<double>(kRefHeight));
    cmd.gx = seed.x.gain(z);
    cmd.gy = seed.y.gain(z);
    cmd.slope = ((static_cast<double>(reticle_720.x + target_720.x) / 2560.0) - 0.5) * seed.x.coupling();
    const double dy_px = static_cast<double>(target_720.y - reticle_720.y);
    const double dx_px = static_cast<double>(target_720.x - reticle_720.x);
    cmd.dy = static_cast<int>(std::lround(dy_px * cmd.gy * scales.second / eff_v));
    cmd.dx = static_cast<int>(std::lround((dx_px - cmd.slope * dy_px) * cmd.gx * scales.first));
    return cmd;
}

std::optional<ProbeMeasurement> evaluate_probe_measurement(Point before_reticle_720,
                                                           Point after_reticle_720,
                                                           Point target_720,
                                                           std::pair<double, double> scene_shift_xy,
                                                           const ProbeCommand& sent,
                                                           double vertical_scale) noexcept {
    const double eff_v = (std::isfinite(vertical_scale) && vertical_scale > 0.25) ? vertical_scale : 1.0;
    const double mx = static_cast<double>(after_reticle_720.x - before_reticle_720.x) - scene_shift_xy.first;
    const double my = static_cast<double>(after_reticle_720.y - before_reticle_720.y) - scene_shift_xy.second;
    const double active = mx - sent.slope * my;
    if (std::abs(active) < 14.0 || std::abs(my) < 14.0 ||
        static_cast<double>(sent.dx) * active <= 0.0 ||
        static_cast<double>(sent.dy) * my <= 0.0) {
        return std::nullopt;
    }
    if (!(sent.gx > 1e-6) || !(sent.gy > 1e-6)) {
        return std::nullopt;
    }
    const double rx = static_cast<double>(sent.dx) / (sent.gx * active);
    const double ry = static_cast<double>(sent.dy) * eff_v / (sent.gy * my);
    if (!is_finite_in_range(rx, kMinValidScale, kMaxValidScale) ||
        !is_finite_in_range(ry, kMinValidScale, kMaxValidScale)) {
        return std::nullopt;
    }
    const double err = std::hypot(
        static_cast<double>(before_reticle_720.x) + mx - static_cast<double>(target_720.x),
        static_cast<double>(before_reticle_720.y) + my - static_cast<double>(target_720.y));
    return ProbeMeasurement{rx, ry, err};
}

std::optional<double> robust_calibration_scale(const std::vector<double>& values, int minimum) {
    if (minimum <= 0 || static_cast<int>(values.size()) < minimum) {
        return std::nullopt;
    }
    std::vector<double> finite_vals;
    finite_vals.reserve(values.size());
    for (double v : values) {
        if (std::isfinite(v) && v > 0.0) {
            finite_vals.push_back(v);
        }
    }
    if (static_cast<int>(finite_vals.size()) < minimum) {
        return std::nullopt;
    }
    const double center = common::median_small(std::vector<double>(finite_vals));
    if (!(center > 0.0)) {
        return std::nullopt;
    }
    std::vector<double> good;
    good.reserve(finite_vals.size());
    for (double v : finite_vals) {
        if (std::abs(v / center - 1.0) <= 0.16) {
            good.push_back(v);
        }
    }
    const int need = std::max(minimum, static_cast<int>(std::ceil(0.65 * static_cast<double>(finite_vals.size()))));
    if (static_cast<int>(good.size()) < need) {
        return std::nullopt;
    }
    return common::median_small(std::move(good));
}

std::string format_calibration_failure_cn(int samples,
                                          const std::vector<double>& checks,
                                          int missing_bg,
                                          int rejected,
                                          int rebased) {
    if (samples < 4) {
        if (missing_bg > 0 && missing_bg >= std::max(rejected, rebased)) {
            return "背景位移未能可靠匹配 " + std::to_string(missing_bg) +
                   " 次，有效抛竿样本 " + std::to_string(samples) + "/4，未保存";
        }
        return "有效抛竿样本不足 " + std::to_string(samples) + "/4，位移无效 " +
               std::to_string(rejected) + " 次，重新定位 " + std::to_string(rebased) + " 次，未保存";
    }
    if (checks.empty()) {
        return "已有 " + std::to_string(samples) + " 个拟合样本，未取得有效复核结果，背景匹配失败 " +
               std::to_string(missing_bg) + " 次，未保存";
    }
    double max_err = 0.0;
    bool any_over_strict = false;
    for (double e : checks) {
        max_err = std::max(max_err, e);
        if (e > static_cast<double>(kCalibrationCheckPx)) {
            any_over_strict = true;
        }
    }
    if (any_over_strict) {
        return "未取得两次合格复核，最大误差 " + format_double_fixed(max_err, 1) +
               " 像素，需一次不超过 " + std::to_string(kCalibrationCheckPx) +
               "、另一次不超过 " + std::to_string(kCalibrationSoftCheckPx) + " 像素，未保存";
    }
    return "有效复核 " + std::to_string(checks.size()) + " 次，未连续通过两次有效复核，背景匹配失败 " +
           std::to_string(missing_bg) + " 次，未保存";
}

// ============================================================================
// 5. 移动端纯触控一键 / 原地校准执行器
// ============================================================================

namespace {

class MobileSixPondCalibrator {
public:
    MobileSixPondCalibrator(TaskContext& ctx,
                            const SixPondCalibrateConfig& cfg,
                            VirtualJoystick& stick,
                            internal::SixPondNavigator& nav,
                            const internal::SixPondAiModels& ai,
                            SixPondCalibrationStore& store,
                            SixPondCalibrateResult& out)
        : ctx_(ctx), cfg_(cfg), stick_(stick), nav_(nav), ai_(ai), store_(store), out_(out) {}

    bool run() {
        const auto init_cap = internal::capture_six_frame(ctx_, /*require_aspect_16_9=*/true);
        if (init_cap.stopped) {
            return abort_stopped();
        }
        if (!init_cap.ok) {
            return fail(init_cap.aspect_invalid ? "SIX_POND_UNSUPPORTED_ASPECT" : "CAPTURE_FAILED",
                        init_cap.error);
        }
        frame_w_ = init_cap.raw.width();
        frame_h_ = init_cap.raw.height();

        if (ctx_.hud_probe == nullptr) {
            return fail("MISSING_HUD_PROBE", "缺少 HUD 探针，无法执行六池校准");
        }
        if (!ctx_.hud_probe->is_idle_hud(init_cap.raw.view(), *ctx_.mapper)) {
            return fail("SIX_POND_NOT_IDLE", "开始校准前请回到钓鱼空闲主界面");
        }

        SixPondDeviceProfile profile = store_.load_profile(frame_w_, frame_h_)
                                           .value_or(SixPondDeviceProfile{2, frame_w_, frame_h_, std::nullopt, std::nullopt, {}});
        if (profile.ppd.has_value()) {
            nav_.apply_device_profile(profile);
        }

        if (!nav_.pitch_to_top_down(/*initial=*/true)) {
            if (ctx_.should_stop()) return abort_stopped();
            return fail("SIX_POND_PITCH_FAILED", "压至俯视角失败，无法开始校准");
        }

        auto bank_res = nav_.confirm_current_station_index({0, 1});
        if (!bank_res.ok()) {
            if (ctx_.should_stop()) return abort_stopped();
            return fail("SIX_POND_STATION_UNKNOWN",
                        "请站在六池钓位，正对双池分界（a1）或单池（a2），保持游戏界面空闲");
        }
        int station_idx = bank_res.value;
        const SixPondStation* station = &station_at(station_idx);

        std::string pool_err;
        const auto pools = usable_calibration_pools(cfg_.mode, *station, &pool_err);
        if (!pool_err.empty()) {
            return fail("SIX_POND_CALIB_STATION_MISMATCH", pool_err);
        }

        const bool is_auto = (cfg_.mode == SixPondCalibrateMode::AutoAll);
        if (is_auto || !pools.empty()) {
            const auto check_rod = internal::capture_six_frame(ctx_, true);
            if (check_rod.stopped) return abort_stopped();
            if (!check_rod.ok || !ctx_.hud_probe->is_rod_equipped(check_rod.raw.view(), *ctx_.mapper)) {
                return fail("SIX_POND_ROD_NOT_EQUIPPED", "校准开始前请先装备鱼竿，确认右下角鱼竿图标可见");
            }
        }

        detail::emit_info(ctx_, "开始双排六池校准（模式=" + std::string(calibrate_mode_to_string(cfg_.mode)) +
                                    "，起始钓位=" + std::string(station->name) + "）");

        // 1) 转向灵敏度校准
        if (cfg_.mode == SixPondCalibrateMode::Camera ||
            cfg_.mode == SixPondCalibrateMode::Both ||
            cfg_.mode == SixPondCalibrateMode::AutoAll) {
            detail::emit_info(ctx_, "正在原地分段往返转镜，左右各测到约 90°");
            const auto ppd_res = calibrate_camera(*station);
            if (!ppd_res.ok()) {
                if (ctx_.should_stop()) return abort_stopped();
                return fail("SIX_POND_CAMERA_CALIB_FAILED", ppd_res.error);
            }
            const auto post_bank = nav_.confirm_current_station_index({station_idx});
            if (!post_bank.ok()) {
                if (ctx_.should_stop()) return abort_stopped();
                return fail("SIX_POND_CAMERA_POST_BANK", "转向校准后未确认回到原钓位，未保存");
            }
            profile.ppd = ppd_res.value;
            nav_.set_ppd(ppd_res.value, /*calibrated=*/true);
            const auto saved = store_.save_profile(profile);
            if (!saved.ok()) {
                return fail("SIX_POND_CALIB_SAVE_FAILED", saved.error);
            }
            out_.camera_calibrated = true;
            out_.calibrated_ppd = ppd_res.value;
            if (const auto p = store_.resolve_profile_path(frame_w_, frame_h_); p.has_value()) {
                out_.saved_profile_path = p->string();
            }
            detail::emit_info(ctx_, "转向校准已保存：每度 " + format_double_fixed(ppd_res.value, 3) +
                                        " px720（90° 约 " +
                                        std::to_string(static_cast<int>(std::lround(90.0 * ppd_res.value))) + " px）");
        }

        // 2) 分池抛竿响应校准
        for (int pool_num : pools) {
            if (ctx_.should_stop()) {
                return abort_stopped();
            }
            if (is_auto && pool_num == 1 && station_idx == 0) {
                detail::emit_info(ctx_, "正在从 a1 右转前往 a2，站稳后校准 A1 池");
                const auto adv = nav_.advance_to_station(station_at(0), station_at(1), /*current_leg=*/0);
                nav_.stop_moving(TouchReleaseReason::Interact);
                if (adv.stopped || ctx_.should_stop()) {
                    return abort_stopped();
                }
                if (!adv.ok) {
                    return fail("SIX_POND_TRANSFER_A2_FAILED",
                                "从 a1 前往 a2 失败（" + adv.error + "），已保存项目不受影响");
                }
                if (!internal::sleep_checked(ctx_, 0.18)) {
                    return abort_stopped();
                }
                const auto a2_check = nav_.confirm_current_station_index({1});
                if (!a2_check.ok()) {
                    return fail("SIX_POND_A2_UNVERIFIED", "未确认到达 a2 单池钓位，未开始 A1 校准");
                }
                station_idx = 1;
                station = &station_at(1);
            }

            const auto pool_res = calibrate_single_pool(*station, station_idx, profile, pool_num, is_auto);
            if (ctx_.should_stop()) {
                return abort_stopped();
            }
            if (pool_res.ok()) {
                profile.pools[pool_num] = pool_res.value;
                const auto saved = store_.save_profile(profile);
                if (!saved.ok()) {
                    return fail("SIX_POND_CALIB_SAVE_FAILED", saved.error);
                }
                out_.calibrated_pools[pool_num] = pool_res.value;
                if (const auto p = store_.resolve_profile_path(frame_w_, frame_h_); p.has_value()) {
                    out_.saved_profile_path = p->string();
                }
                detail::emit_info(ctx_, std::to_string(pool_num) + " 号池校准已保存：横向系数 " +
                                            format_double_fixed(pool_res.value.x, 4) + "，纵向系数 " +
                                            format_double_fixed(pool_res.value.y, 4));
            } else if (is_auto) {
                out_.failed_pools.push_back(pool_num);
                detail::emit_warn(ctx_, std::to_string(pool_num) + " 号池未通过（保留已有配置）：" + pool_res.error);
            } else {
                return fail("SIX_POND_POOL_CALIB_FAILED",
                            std::to_string(pool_num) + " 号池未通过：" + pool_res.error + "。已保存项不受影响");
            }
        }

        if (!out_.failed_pools.empty()) {
            std::string failed_list;
            for (std::size_t i = 0; i < out_.failed_pools.size(); ++i) {
                if (i > 0) failed_list += "、";
                failed_list += std::to_string(out_.failed_pools[i]);
            }
            return fail("SIX_POND_CALIB_PARTIAL",
                        "校准部分完成，" + failed_list + " 号池未通过，其余项目已独立保存");
        }

        out_.ok = true;
        out_.message = "双排六池校准已完成（转向灵敏度将于下次巡回生效，分池系数已保存）";
        return true;
    }

private:
    bool abort_stopped() {
        stick_.release_all(TouchReleaseReason::UserStop);
        out_.ok = false;
        out_.stopped_by_user = true;
        out_.error_code = "TASK_CANCELLED";
        out_.message = "手动停止校准";
        return false;
    }

    bool fail(std::string code, std::string msg) {
        stick_.release_all(TouchReleaseReason::Risk);
        out_.ok = false;
        out_.error_code = std::move(code);
        out_.message = std::move(msg);
        return false;
    }

    // 连续两帧读取稳定网格航向角（偏差 < 0.65°）。
    struct StableHeading {
        bool ok = false;
        Image raw;
        Image norm_720;
        double yaw_deg = 0.0;
    };
    StableHeading read_stable_heading() {
        StableHeading prev{};
        bool has_prev = false;
        for (int i = 0; i < 7; ++i) {
            if (!internal::sleep_checked(ctx_, 0.08)) return {};
            const auto cap = internal::capture_six_frame(ctx_, true);
            if (!cap.ok) return {};
            const auto yaw = estimate_pair_grid_yaw(cap.norm_720.view());
            if (yaw.has_value() && has_prev &&
                internal::frames_visually_distinct(prev.norm_720.view(), cap.norm_720.view()) &&
                std::abs(*yaw - prev.yaw_deg) < 0.65) {
                return StableHeading{true, cap.raw, cap.norm_720, 0.5 * (*yaw + prev.yaw_deg)};
            }
            if (yaw.has_value()) {
                prev = StableHeading{true, cap.raw, cap.norm_720, *yaw};
                has_prev = true;
            } else {
                has_prev = false;
            }
        }
        return {};
    }

    Result<double> calibrate_camera(const SixPondStation&) {
        PETIT_OP_SPAN(common::OpCategory::CameraTurn, "six_pond_calib_camera");
        std::vector<double> readings;
        readings.reserve(16u);

        auto probe = [&](double dx_720) -> Result<double> {
            const auto st = read_stable_heading();
            if (!st.ok) {
                return Result<double>::failure("镜头角度未稳定");
            }
            if (!ctx_.hud_probe->is_idle_hud(st.raw.view(), *ctx_.mapper)) {
                return Result<double>::failure("镜头校准时界面被遮挡");
            }
            const PolarSignature before = compute_polar_signature(st.norm_720.view());
            if (!nav_.burst_yaw(dx_720, /*resume_move=*/false)) {
                return Result<double>::failure("发送水平转镜触控失败");
            }
            if (!internal::sleep_checked(ctx_, 0.12)) {
                return Result<double>::failure("手动停止");
            }
            const auto ed = read_stable_heading();
            if (!ed.ok) {
                return Result<double>::failure("转镜后角度未稳定");
            }
            const PolarShiftResult ps = estimate_polar_rotation_shift(before, compute_polar_signature(ed.norm_720.view()));
            const double delta = unwrap_grid_angle(st.yaw_deg, ed.yaw_deg, static_cast<double>(ps.delta_deg), 90.0);
            const double signed_delta = (dx_720 >= 0.0 ? 1.0 : -1.0) * delta;
            nav_.log_debug("cal_yaw dx=" + std::to_string(static_cast<int>(std::lround(dx_720))) +
                           " deg=" + format_double_fixed(delta, 2) +
                           " polar=" + std::to_string(ps.delta_deg) +
                           " q=" + format_double_fixed(ps.quality, 3));
            if (signed_delta < 0.45 || signed_delta > 41.0 ||
                std::abs(delta - static_cast<double>(ps.delta_deg)) > 4.0 ||
                ps.quality < 0.25) {
                return Result<double>::failure("镜头响应不明确，请确认画面未遮挡");
            }
            if (std::abs(delta) >= 4.0) {
                readings.push_back(dx_720 / delta);
            }
            return Result<double>::success(delta);
        };

        // 移动端小步探针（~11°）：24px@720p 对应 ~5.2° 足够触发 4° 阈值且安全
        const double small_dx = std::clamp(nav_.ppd() * 10.0, 24.0, 90.0);
        const auto s1 = probe(small_dx);
        if (!s1.ok()) return s1;
        const auto s2 = probe(-small_dx);
        if (!s2.ok()) return s2;
        if (std::abs(s1.value + s2.value) > 2.5) {
            return Result<double>::failure("镜头初测未回到原方向");
        }
        double estimate = (2.0 * small_dx) / std::max(1e-6, s1.value - s2.value);
        const double medium_dx = std::clamp(estimate * 16.0, 25.0, 960.0);
        const auto m1 = probe(medium_dx);
        if (!m1.ok()) return m1;
        const auto m2 = probe(-medium_dx);
        if (!m2.ok()) return m2;
        if (std::abs(m1.value + m2.value) > 2.5) {
            return Result<double>::failure("镜头往返偏差过大，未保存");
        }
        estimate = (2.0 * medium_dx) / std::max(1e-6, m1.value - m2.value);
        nav_.set_ppd(estimate);
        if (auto t0 = nav_.turn_degrees(0.0); !t0.ok()) {
            return Result<double>::failure("镜头回正失败：" + t0.error);
        }

        // 左右各扫 3x30° = 90° 并往返归零
        for (int side : {1, -1}) {
            const double step_dx = std::clamp(30.0 * estimate, 45.0, 1800.0);
            double arc = 0.0;
            for (int dir : {side, -side}) {
                for (int k = 0; k < 3; ++k) {
                    const auto pr = probe(static_cast<double>(dir) * step_dx);
                    if (!pr.ok()) return pr;
                    arc += pr.value;
                }
                if (dir == side && (side * arc < 77.0 || side * arc > 103.0)) {
                    return Result<double>::failure("大角度转向未达到预期，请检查镜头灵敏度");
                }
            }
            if (std::abs(arc) > 8.0) {
                return Result<double>::failure("大角度往返后朝向偏差过大，未保存");
            }
            if (!readings.empty()) {
                estimate = common::median_small(std::vector<double>(readings));
                nav_.set_ppd(estimate);
            }
            if (auto t0 = nav_.turn_degrees(0.0); !t0.ok()) {
                return Result<double>::failure("大角度回正失败：" + t0.error);
            }
        }

        const auto robust = robust_calibration_scale(readings, 10);
        if (!robust.has_value() || !is_finite_in_range(*robust, kMinValidPpd, kMaxValidPpd)) {
            return Result<double>::failure("转向测量波动过大，未保存");
        }
        int consistent = 0;
        for (double v : readings) {
            if (std::abs(v / *robust - 1.0) < 0.07) ++consistent;
        }
        if (consistent < 10) {
            return Result<double>::failure("转向测量一致性不足，未保存");
        }
        return Result<double>::success(*robust);
    }

    Result<SixPondPoolScale> calibrate_single_pool(const SixPondStation& station,
                                                   int station_idx,
                                                   const SixPondDeviceProfile& profile,
                                                   int pool_num,
                                                   bool is_auto) {
        PETIT_OP_SPAN(common::OpCategory::Action, "six_pond_calib_pool");
        const auto seed_res = store_.load_seed(pool_num);
        if (!seed_res.ok()) {
            return Result<SixPondPoolScale>::failure("缺少 " + std::to_string(pool_num) + " 号池默认倍率表：" +
                                                     seed_res.error);
        }
        const SixPondFlickSeed& seed = seed_res.value;
        const int max_attempts = is_auto ? 2 : 1;
        std::string last_err = "试抛样本不足";

        for (int attempt = 1; attempt <= max_attempts; ++attempt) {
            if (ctx_.should_stop()) {
                return Result<SixPondPoolScale>::failure("手动停止");
            }
            detail::emit_info(ctx_, "正在校准 " + std::to_string(pool_num) + " 号池（第 " +
                                        std::to_string(attempt) + "/" + std::to_string(max_attempts) + " 次）");
            const auto trial = run_pool_aim_probes(station, seed, profile, pool_num);
            if (ctx_.should_stop()) {
                return Result<SixPondPoolScale>::failure("手动停止");
            }
            if (trial.ok()) {
                const auto bank_ok = nav_.confirm_current_station_index({station_idx});
                if (!bank_ok.ok()) {
                    return Result<SixPondPoolScale>::failure("试抛后未确认原钓位");
                }
                SixPondPoolScale entry{};
                entry.x = trial.value.first;
                entry.y = trial.value.second;
                entry.id = generate_hex12_token();
                return Result<SixPondPoolScale>::success(std::move(entry));
            }
            last_err = trial.error;
            if (attempt < max_attempts) {
                const auto bank_ok = nav_.confirm_current_station_index({station_idx});
                if (!bank_ok.ok()) {
                    return Result<SixPondPoolScale>::failure("试抛后未确认原钓位，停止重试：" + last_err);
                }
                detail::emit_info(ctx_, std::to_string(pool_num) + " 号池样本不足，站位完好，自动补试一次");
            }
        }
        return Result<SixPondPoolScale>::failure(last_err);
    }

    // 移动端单指按住抛竿摇杆进行多点试抛与双向岸线配准拟合，离开作用域强制释放触点并收竿。
    Result<std::pair<double, double>> run_pool_aim_probes(const SixPondStation& station,
                                                          const SixPondFlickSeed& seed,
                                                          const SixPondDeviceProfile& profile,
                                                          int pool_num) {
        if (ctx_.touch == nullptr || ctx_.mapper == nullptr) {
            return Result<std::pair<double, double>>::failure("缺少触控或坐标映射器");
        }
        const Point cast_pt = ctx_.mapper->point("cast_button");
        const double ui_scale = ctx_.mapper->scale();
        double finger_x = static_cast<double>(cast_pt.x);
        double finger_y = static_cast<double>(cast_pt.y);
        const Rect safe_rect = ctx_.mapper->safe_rect();
        const double max_stick_r_px = kCastStickAntiWindupRadius720 * ui_scale;

        if (!ctx_.touch->down(0, cast_pt.x, cast_pt.y)) {
            return Result<std::pair<double, double>>::failure("按下抛竿按钮失败");
        }
        auto release_guard = common::make_scope_guard([&]() {
            (void)ctx_.touch->up(0);
            if (!ctx_.should_stop()) {
                (void)internal::sleep_checked(ctx_, 0.35);
                (void)fishing_core::retract_cast_and_wait(ctx_);
            }
        });

        // 严格遵守移动端 260ms 长按起手静止门限，防止误触发滑屏转镜
        if (!internal::sleep_checked(ctx_, kCastHoldBeforeDragS)) {
            return Result<std::pair<double, double>>::failure("手动停止");
        }

        auto move_cast_finger = [&](int dx_units, int dy_units, bool* out_clamped = nullptr) -> bool {
            if (out_clamped != nullptr) *out_clamped = false;
            if (exceeds_calibration_step_limit(dx_units, dy_units)) {
                return false;
            }
            // 将校准控制单位按抛竿盘安全比例折算为单指拖拽像素（确保停留在抛竿圆盘防撞墙范围内）
            const double scale_px = ui_scale * 0.16;
            const double target_fx = finger_x + static_cast<double>(dx_units) * scale_px;
            const double target_fy = finger_y + static_cast<double>(dy_units) * scale_px;
            double ox = target_fx - static_cast<double>(cast_pt.x);
            double oy = target_fy - static_cast<double>(cast_pt.y);
            bool clamped = false;
            const double r = std::hypot(ox, oy);
            if (r > max_stick_r_px && r > 1e-6) {
                ox *= (max_stick_r_px / r);
                oy *= (max_stick_r_px / r);
                clamped = true;
            }
            const double raw_dst_x = static_cast<double>(cast_pt.x) + ox;
            const double raw_dst_y = static_cast<double>(cast_pt.y) + oy;
            const double dst_x = std::clamp(raw_dst_x,
                                            static_cast<double>(safe_rect.x + 8),
                                            static_cast<double>(safe_rect.right() - 8));
            const double dst_y = std::clamp(raw_dst_y,
                                            static_cast<double>(safe_rect.y + 8),
                                            static_cast<double>(safe_rect.bottom() - 8));
            if (std::abs(dst_x - raw_dst_x) > 1e-3 || std::abs(dst_y - raw_dst_y) > 1e-3) {
                clamped = true;
            }
            if (out_clamped != nullptr) *out_clamped = clamped;
            const int steps = std::max(2, static_cast<int>(std::ceil(
                                              std::hypot(dst_x - finger_x, dst_y - finger_y) / (28.0 * ui_scale))));
            for (int s = 1; s <= steps; ++s) {
                if (ctx_.should_stop() || !ctx_.touch->is_pressed(0)) {
                    return false;
                }
                const double t = static_cast<double>(s) / static_cast<double>(steps);
                const int mx = static_cast<int>(std::lround(finger_x + (dst_x - finger_x) * t));
                const int my = static_cast<int>(std::lround(finger_y + (dst_y - finger_y) * t));
                if (!ctx_.touch->move(0, mx, my)) {
                    return false;
                }
                if (s < steps && !internal::sleep_checked(ctx_, 0.020)) {
                    return false;
                }
            }
            finger_x = dst_x;
            finger_y = dst_y;
            return true;
        };

        std::optional<int> last_divider;
        int total_guides = 0;
        int guides_since_sample = 0;

        auto locate_pool_water = [&](const ImageView& raw, const ImageView& norm_720,
                                     Image& out_zone, Image& out_water_720) {
            const auto seg = nav_.segment_water(raw);
            if (seg.water.mask_small.empty()) {
                out_zone = {};
                out_water_720 = {};
                return;
            }
            const Image full_water = upscale_water_mask(seg.water.mask_small.view(), kRefWidth, kRefHeight);
            DividerDetectInfo dinfo{};
            out_zone = build_pool_zone_mask(norm_720, pool_num, full_water.view(), last_divider, &dinfo);
            if (out_zone.empty()) {
                out_water_720 = {};
                return;
            }
            if (dinfo.selected.has_value()) {
                last_divider = dinfo.selected;
            }
            out_water_720 = Image(kRefWidth, kRefHeight, PixelFormat::Gray8, 0u);
            for (int y = 0; y < kRefHeight; ++y) {
                const std::uint8_t* wrow = full_water.row(y);
                const std::uint8_t* zrow = out_zone.row(y);
                std::uint8_t* drow = out_water_720.row(y);
                for (int x = 0; x < kRefWidth; ++x) {
                    drow[x] = (wrow[x] > 0u && zrow[x] > 0u) ? 255u : 0u;
                }
            }
        };

        struct RingAcquireResult {
            bool ok = false;
            bool interrupted = false;
            bool red_only = false;
            Image raw;
            Image norm_720;
            BobberHit ring{};
            std::string error;
        };
        auto scales = profile.scales_for_pool(pool_num);

        auto wait_stable_white_ring = [&](bool initial) -> RingAcquireResult {
            RingAcquireResult res{};
            double wait_s = initial ? 0.25 : 0.16;
            const int limit = initial ? 20 : 16;
            std::optional<Point> prev_xy;
            int prev_kind = -1; // 0=idle,1=white,2=red,3=missing
            int streak = 0;
            int guide_attempts = 0;
            int divider_failures = 0;
            int outside = 0;
            std::array<int, 4> counts{};

            for (int i = 0; i < limit; ++i) {
                if (!internal::sleep_checked(ctx_, wait_s)) {
                    res.error = "手动停止";
                    return res;
                }
                wait_s = 0.085;
                if (!ctx_.touch->is_pressed(0)) {
                    res.error = "校准时失去抛竿按住状态";
                    return res;
                }
                const auto cap = internal::capture_six_frame(ctx_, true);
                if (!cap.ok) {
                    res.error = cap.error;
                    return res;
                }
                const bool idle = ctx_.hud_probe->is_idle_hud(cap.raw.view(), *ctx_.mapper);
                const auto ret = idle ? std::nullopt
                                      : detect_reticle_720(ctx_, cap.raw.view(), cap.norm_720.view(), ai_, cfg_.use_onnx);
                int kind = 3;
                if (idle) kind = 0;
                else if (ret.has_value() && (ret->state == BobberState::Hit || ret->state == BobberState::Miss)) kind = 1;
                else if (ret.has_value() && ret->state == BobberState::Red) kind = 2;
                ++counts[static_cast<std::size_t>(kind)];

                const bool same_kind = (kind == prev_kind);
                streak = same_kind ? (streak + 1) : 1;
                const double jitter = (same_kind && ret.has_value() && prev_xy.has_value())
                                          ? std::hypot(static_cast<double>(ret->center.x - prev_xy->x),
                                                       static_cast<double>(ret->center.y - prev_xy->y))
                                          : 1e9;
                prev_kind = kind;
                prev_xy = ret.has_value() ? std::optional<Point>(ret->center) : std::nullopt;

                if (kind == 1 && ret.has_value()) {
                    if (jitter > 7.0) {
                        continue;
                    }
                    Image zone, w720;
                    locate_pool_water(cap.raw.view(), cap.norm_720.view(), zone, w720);
                    if (zone.empty()) {
                        ++divider_failures;
                        continue;
                    }
                    const int rx = std::clamp(ret->center.x, 0, kRefWidth - 1);
                    const int ry = std::clamp(ret->center.y, 0, kRefHeight - 1);
                    if (zone.row(ry)[rx] > 0u) {
                        res.ok = true;
                        res.red_only = (guide_attempts == 1 && counts[2] >= 2 &&
                                        outside == 0 && divider_failures == 0 && counts[3] == 0 && counts[0] == 0);
                        res.raw = cap.raw;
                        res.norm_720 = cap.norm_720;
                        res.ring = *ret;
                        return res;
                    }
                    ++outside;
                    res.interrupted = true;
                } else if (kind == 2) {
                    res.interrupted = true;
                    if (jitter > 12.0) continue;
                } else if (kind != 3 || streak < 3) {
                    continue;
                }

                if (guide_attempts >= 3 || i >= limit - 2) {
                    continue;
                }
                if (guides_since_sample >= 6 || total_guides >= 12) {
                    res.error = "落点连续纠偏后仍不稳定，已停止本池试抛";
                    return res;
                }
                Image zone, w720;
                locate_pool_water(cap.raw.view(), cap.norm_720.view(), zone, w720);
                const auto rec_pt = choose_recovery_target(w720.view(), station.is_double(), ret, guide_attempts, pool_num);
                if (!rec_pt.has_value()) {
                    continue;
                }
                const Point origin = ret.has_value() ? ret->center : Point{640, 300};
                const auto cmd = compute_probe_response(seed, origin, *rec_pt, 1.0, scales);
                const double factor = std::min({1.0,
                                                520.0 / std::max(1.0, static_cast<double>(std::abs(cmd.dx))),
                                                350.0 / std::max(1.0, static_cast<double>(std::abs(cmd.dy)))});
                const int gdx = static_cast<int>(std::lround(static_cast<double>(cmd.dx) * factor));
                const int gdy = static_cast<int>(std::lround(static_cast<double>(cmd.dy) * factor));
                if (move_cast_finger(gdx, gdy)) {
                    res.interrupted = true;
                    ++guide_attempts;
                    ++total_guides;
                    ++guides_since_sample;
                    prev_kind = -1;
                    prev_xy.reset();
                    streak = 0;
                    wait_s = 0.22;
                }
            }
            if (divider_failures > 0 && divider_failures >= outside) {
                res.error = station.is_double() ? "白圈已稳定，但未能确认双池分界" : "白圈已稳定，但水面不明确";
            } else if (outside > 0) {
                res.error = "白圈已稳定，但未能移入 " + std::to_string(pool_num) + " 号池";
            } else if (counts[2] >= 2) {
                res.error = "发现红色禁抛圈，未能转移到稳定水面，本次未保存";
            } else if (counts[0] >= limit / 2) {
                res.error = "游戏未稳定进入瞄准状态，请检查鱼竿与体力";
            } else {
                res.error = "未检测到稳定落点指示圈，未保存";
            }
            return res;
        };

        auto cur = wait_stable_white_ring(/*initial=*/true);
        if (!cur.ok) {
            return Result<std::pair<double, double>>::failure(cur.error);
        }

        std::vector<double> xs;
        std::vector<double> ys;
        std::vector<double> check_errors;
        struct PriorCheck {
            int step = -1;
            std::pair<double, double> scales{1.0, 1.0};
            double error_px = 0.0;
        };
        std::optional<PriorCheck> previous_check;
        bool fit_ready = false;
        bool weak = false;
        int missing_bg = 0;
        int rejected = 0;
        int rebased = 0;

        for (int step = 0; step < kCalibrationMaxProbes; ++step) {
            if (ctx_.should_stop()) {
                return Result<std::pair<double, double>>::failure("手动停止");
            }
            Image zone, w720;
            locate_pool_water(cur.raw.view(), cur.norm_720.view(), zone, w720);
            auto target = choose_calibration_target(w720.view(), cur.ring.center, step, weak, pool_num);
            if (!target.has_value()) {
                return Result<std::pair<double, double>>::failure("落点附近没有足够的可用水面");
            }
            ProbeCommand sent = compute_probe_response(seed, cur.ring.center, *target, 1.0, scales);
            if (exceeds_calibration_step_limit(sent.dx, sent.dy)) {
                target = choose_calibration_target(w720.view(), cur.ring.center, step, /*weak=*/true, pool_num);
                if (!target.has_value()) {
                    return Result<std::pair<double, double>>::failure("当前池内缺少安全的短距离落点");
                }
                sent = compute_probe_response(seed, cur.ring.center, *target, 1.0, scales);
                if (exceeds_calibration_step_limit(sent.dx, sent.dy)) {
                    scales = {1.0, 1.0};
                    previous_check.reset();
                    fit_ready = false;
                    xs.clear();
                    ys.clear();
                    sent = compute_probe_response(seed, cur.ring.center, *target, 1.0, scales);
                    if (exceeds_calibration_step_limit(sent.dx, sent.dy)) {
                        return Result<std::pair<double, double>>::failure("默认倍率下短距离试抛仍超出安全步长");
                    }
                }
            }

            bool finger_clamped = false;
            if (!move_cast_finger(sent.dx, sent.dy, &finger_clamped)) {
                return Result<std::pair<double, double>>::failure("发送校准拖拽指令失败");
            }
            auto next = wait_stable_white_ring(/*initial=*/false);
            if (!next.ok) {
                return Result<std::pair<double, double>>::failure(next.error);
            }
            if (next.interrupted) {
                if (!(next.red_only && previous_check.has_value() && previous_check->step == step - 1)) {
                    previous_check.reset();
                }
                weak = true;
                ++rebased;
                cur = std::move(next);
                continue;
            }
            // 手指被抛竿圆盘上限或安全边界钳位时，实际发送位移小于 sent.dx/dy，跳过拟合采样避免拉偏倍率。
            if (finger_clamped) {
                previous_check.reset();
                weak = true;
                ++rebased;
                cur = std::move(next);
                continue;
            }

            SceneShiftInfo shift_info{};
            const auto bg = estimate_scene_shift(
                cur.norm_720.view(), next.norm_720.view(), cur.ring.center, next.ring.center, &shift_info);
            weak = !bg.has_value();
            const auto obs = bg.has_value()
                                 ? evaluate_probe_measurement(cur.ring.center, next.ring.center, *target, *bg, sent, 1.0)
                                 : std::nullopt;
            if (!obs.has_value()) {
                if (!bg.has_value()) ++missing_bg;
                else ++rejected;
                if (cfg_.six_debug) {
                    internal::save_masked_debug_bmp(ctx_, cur.norm_720.view(), "six_pond",
                                                    "cal_pair_before_p" + std::to_string(pool_num) + ".bmp");
                    internal::save_masked_debug_bmp(ctx_, next.norm_720.view(), "six_pond",
                                                    "cal_pair_after_p" + std::to_string(pool_num) + ".bmp");
                }
                if (bg.has_value() || !previous_check.has_value() || previous_check->step != step - 1) {
                    previous_check.reset();
                }
                cur = std::move(next);
                continue;
            }

            cur = std::move(next);
            guides_since_sample = 0;

            if (fit_ready) {
                check_errors.push_back(obs->error_px);
                if (obs->error_px <= static_cast<double>(kCalibrationSoftCheckPx)) {
                    if (previous_check.has_value() &&
                        previous_check->scales == scales &&
                        (step - previous_check->step == 1 || step - previous_check->step == 2) &&
                        std::min(previous_check->error_px, obs->error_px) <= static_cast<double>(kCalibrationCheckPx)) {
                        detail::emit_info(ctx_, std::to_string(pool_num) + " 号池复核通过：误差 " +
                                                    format_double_fixed(previous_check->error_px, 1) + " / " +
                                                    format_double_fixed(obs->error_px, 1) + " px");
                        return Result<std::pair<double, double>>::success(scales);
                    }
                    previous_check = PriorCheck{step, scales, obs->error_px};
                    continue;
                }
                previous_check.reset();
            }

            xs.push_back(obs->rx);
            ys.push_back(obs->ry);
            const int min_need = std::min<int>(3, static_cast<int>(xs.size()));
            const auto sx = robust_calibration_scale(xs, min_need);
            const auto sy = robust_calibration_scale(ys, min_need);
            fit_ready = (xs.size() >= 4u) && sx.has_value() && sy.has_value();
            if (sx.has_value() && sy.has_value() && xs.size() >= 2u) {
                scales = {*sx, *sy};
            } else if (xs.size() >= 6u) {
                return Result<std::pair<double, double>>::failure("抛竿响应不稳定，未保存");
            }
        }

        return Result<std::pair<double, double>>::failure(format_calibration_failure_cn(
            static_cast<int>(xs.size()), check_errors, missing_bg, rejected, rebased));
    }

    TaskContext& ctx_;
    const SixPondCalibrateConfig& cfg_;
    VirtualJoystick& stick_;
    internal::SixPondNavigator& nav_;
    const internal::SixPondAiModels& ai_;
    SixPondCalibrationStore& store_;
    SixPondCalibrateResult& out_;
    int frame_w_ = kRefWidth;
    int frame_h_ = kRefHeight;
};

} // namespace

SixPondCalibrateResult run_six_pond_calibrate(TaskContext& ctx, const SixPondCalibrateConfig& cfg) {
    PETIT_OP_SPAN(common::OpCategory::Action, "six_pond_calibrate");
    SixPondCalibrateResult out{};
    if (!cfg.error.empty()) {
        out.ok = false;
        out.error_code = "INVALID_CONFIG";
        out.message = cfg.error;
        return out;
    }
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr || ctx.mapper == nullptr) {
        out.ok = false;
        out.error_code = "MISSING_CONTEXT";
        out.message = "缺少画面、触控、时钟或坐标映射上下文";
        return out;
    }
    if (ctx.should_stop()) {
        out.ok = false;
        out.stopped_by_user = true;
        out.error_code = "TASK_CANCELLED";
        out.message = "手动停止校准";
        return out;
    }

    detail::emit_info(ctx, "双排六池校准（特定蓝图专用 / 实验性模式，仅支持 16:9 画面，纯移动端触控）。");

    TouchCommandScope touch_gate(*ctx.touch, [&ctx]() { return !ctx.should_stop(); });
    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    fishing_core::ScopedStickStopProbe stop_probe(stick, ctx);
    fishing_core::ScopedStickReleaseGuard release_guard(stick, TouchReleaseReason::UserStop);

    const auto ai = internal::resolve_ai_models(ctx, cfg.use_onnx);
    const double deadline_s = ctx.clock->now_s() + 300.0;
    internal::SixPondNavigator nav(ctx, stick, ai, cfg.use_onnx, /*enable_sprint=*/true, cfg.six_debug, deadline_s);

    std::filesystem::path fallback_writable;
    if ((ctx.resolver == nullptr || ctx.resolver->overrides_root().empty()) && !ctx.debug_root.empty()) {
        fallback_writable = ctx.debug_root;
    }
    SixPondCalibrationStore store(ctx.resolver, std::move(fallback_writable));

    MobileSixPondCalibrator calibrator(ctx, cfg, stick, nav, ai, store, out);
    (void)calibrator.run();
    return out;
}

std::string format_six_pond_calibrate_summary_cn(const SixPondCalibrateResult& r) {
    std::string s = "双排六池校准" + std::string(r.ok ? "完成" : "未完成");
    if (!r.message.empty()) {
        s += "（" + r.message + "）";
    }
    s += "：转向=" + std::string(r.camera_calibrated ? "已校准" : "未更新");
    if (r.calibrated_ppd.has_value()) {
        s += "(" + format_double_fixed(*r.calibrated_ppd, 2) + "px/°)";
    }
    s += "，已保存池=" + std::to_string(r.calibrated_pools.size());
    if (!r.failed_pools.empty()) {
        s += "，未通过池=" + std::to_string(r.failed_pools.size());
    }
    return s;
}

} // namespace petit::six_pond
