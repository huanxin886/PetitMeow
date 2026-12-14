#include "petit/runtime_shot.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <string>

namespace petit {
namespace {

constexpr const char* kShotPrefix = "@@PETIT:SHOT@@ ";
constexpr std::size_t kMaxFieldLen = 48;

std::string normalize_ascii_lower(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (std::isspace(ch)) continue;
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    return out;
}

/// 清理阶段名与节流标签：仅保留安全 ASCII / 下划线 / 连字符，严禁换行符污染 stdout 机器协议行。
std::string sanitize_token(std::string_view raw, std::string_view fallback) {
    std::string out;
    out.reserve(std::min(raw.size(), kMaxFieldLen));
    for (unsigned char ch : raw) {
        if (out.size() >= kMaxFieldLen) break;
        if (std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.') {
            out.push_back(static_cast<char>(ch));
        } else if (ch == ' ' || ch == '/' || ch == ':') {
            out.push_back('_');
        }
    }
    if (out.empty()) {
        out.assign(fallback.data(), fallback.size());
    }
    return out;
}

} // namespace

const char* runtime_shot_kind_name(RuntimeShotKind kind) noexcept {
    switch (kind) {
    case RuntimeShotKind::Stuck: return "stuck";
    case RuntimeShotKind::Fishing: return "fishing";
    case RuntimeShotKind::Fish: return "fish";
    case RuntimeShotKind::Cast: return "cast";
    case RuntimeShotKind::Turnaround: return "turnaround";
    case RuntimeShotKind::PierBypass: return "pier_bypass";
    }
    return "stuck";
}

std::optional<RuntimeShotKind> parse_runtime_shot_kind(std::string_view raw_event) {
    const std::string key = normalize_ascii_lower(raw_event);
    if (key.empty()) return std::nullopt;
    if (key == "stuck" || key == "stall" || key == "route_stall" || key == "boulder") {
        return RuntimeShotKind::Stuck;
    }
    if (key == "fishing" || key == "bite") {
        return RuntimeShotKind::Fishing;
    }
    if (key == "fish" || key == "fish_shadow" || key == "shadow") {
        return RuntimeShotKind::Fish;
    }
    if (key == "cast" || key == "cast_rod") {
        return RuntimeShotKind::Cast;
    }
    if (key == "turnaround" || key == "turn_around" || key == "u_turn") {
        return RuntimeShotKind::Turnaround;
    }
    if (key == "pier_bypass" || key == "pier" || key == "bridge" || key == "bridge_bypass") {
        return RuntimeShotKind::PierBypass;
    }
    return std::nullopt;
}

RuntimeShotThrottle::RuntimeShotThrottle(double window_s) noexcept
    : window_s_(window_s > 0.0 ? window_s : 0.0) {}

bool RuntimeShotThrottle::allow(RuntimeShotKind kind, std::string_view tag, double now_s) {
    if (!std::isfinite(now_s)) return false;
    const std::string kind_name = runtime_shot_kind_name(kind);
    const std::string clean_tag = sanitize_token(tag, kind_name);
    const std::string key = kind_name + "|" + clean_tag;

    if (window_s_ <= 0.0) {
        last_emit_s_[key] = now_s;
        return true;
    }
    const auto it = last_emit_s_.find(key);
    if (it != last_emit_s_.end()) {
        const double delta = now_s - it->second;
        // 时钟回拨（delta < 0）时不误卡死节流器，按新基线放行并更新时间戳
        if (delta >= 0.0 && delta < window_s_) {
            return false;
        }
    }
    last_emit_s_[key] = now_s;
    return true;
}

void RuntimeShotThrottle::reset() {
    last_emit_s_.clear();
}

std::string format_runtime_shot_line(RuntimeShotKind kind,
                                     std::string_view stage,
                                     std::string_view tag,
                                     const JsonValue* meta) {
    const char* event_name = runtime_shot_kind_name(kind);
    const std::string clean_stage = sanitize_token(stage, event_name);
    const std::string clean_tag = sanitize_token(tag.empty() ? clean_stage : tag, event_name);

    JsonValue obj = JsonValue::object();
    obj.set("event", std::string(event_name));
    obj.set("stage", clean_stage);
    obj.set("tag", clean_tag);
    if (meta != nullptr && meta->is_object()) {
        obj.set("meta", *meta);
    }
    return std::string(kShotPrefix) + obj.dump();
}

bool emit_runtime_shot(TaskContext& ctx,
                       RuntimeShotKind kind,
                       std::string_view stage,
                       std::string_view tag,
                       const JsonValue* meta,
                       RuntimeShotThrottle* throttle) {
    if (!ctx.log) return false;
    const char* event_name = runtime_shot_kind_name(kind);
    const std::string effective_tag = sanitize_token(tag.empty() ? stage : tag, event_name);
    if (throttle != nullptr) {
        const double now_s = (ctx.clock != nullptr) ? ctx.clock->now_s() : 0.0;
        if (!throttle->allow(kind, effective_tag, now_s)) {
            return false;
        }
    }
    ctx.emit_log(format_runtime_shot_line(kind, stage, effective_tag, meta));
    return true;
}

bool emit_stuck_shot(TaskContext& ctx,
                     std::string_view stage,
                     std::string_view tag,
                     const JsonValue* meta,
                     RuntimeShotThrottle* throttle) {
    return emit_runtime_shot(ctx, RuntimeShotKind::Stuck, stage, tag, meta, throttle);
}

bool emit_fishing_shot(TaskContext& ctx,
                       std::string_view stage,
                       std::string_view tag,
                       const JsonValue* meta,
                       RuntimeShotThrottle* throttle) {
    return emit_runtime_shot(ctx, RuntimeShotKind::Fishing, stage, tag, meta, throttle);
}

bool emit_fish_shot(TaskContext& ctx,
                    std::string_view stage,
                    std::string_view tag,
                    const JsonValue* meta,
                    RuntimeShotThrottle* throttle) {
    return emit_runtime_shot(ctx, RuntimeShotKind::Fish, stage, tag, meta, throttle);
}

bool emit_cast_shot(TaskContext& ctx,
                    std::string_view stage,
                    std::string_view tag,
                    const JsonValue* meta,
                    RuntimeShotThrottle* throttle) {
    return emit_runtime_shot(ctx, RuntimeShotKind::Cast, stage, tag, meta, throttle);
}

bool emit_turnaround_shot(TaskContext& ctx,
                          std::string_view stage,
                          std::string_view ocean_side,
                          bool force_inland_180,
                          RuntimeShotThrottle* throttle) {
    JsonValue meta = JsonValue::object();
    if (!ocean_side.empty()) {
        meta.set("side", sanitize_token(ocean_side, "unknown"));
    }
    meta.set("force_inland_180", force_inland_180);
    const std::string tag = force_inland_180 ? "turnaround_inland_180" : "turnaround";
    return emit_runtime_shot(ctx, RuntimeShotKind::Turnaround, stage, tag, &meta, throttle);
}

bool emit_pier_bypass_shot(TaskContext& ctx,
                           std::string_view stage,
                           std::string_view ocean_side,
                           int initial_near_feet_px,
                           RuntimeShotThrottle* throttle) {
    JsonValue meta = JsonValue::object();
    if (!ocean_side.empty()) {
        meta.set("side", sanitize_token(ocean_side, "unknown"));
    }
    meta.set("near_feet_px", initial_near_feet_px);
    return emit_runtime_shot(ctx, RuntimeShotKind::PierBypass, stage, "pier_bypass", &meta, throttle);
}

} // namespace petit
