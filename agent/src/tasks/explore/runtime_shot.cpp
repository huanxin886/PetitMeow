#include "petit/runtime_shot.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iterator>
#include <string>

#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/text/ascii_str.hpp"

namespace petit {
namespace {

constexpr std::size_t kMaxStageLen = 48;
constexpr std::size_t kMaxTagLen = 64;

std::string normalize_ascii_lower(std::string_view raw) {
    return common::to_lower_ascii(common::compact_ascii_ws(raw));
}

/// 清理阶段名：仅保留安全 ASCII / 下划线 / 连字符 / 点号，严禁换行符或敏感信息污染 stdout 机器协议行。
std::string sanitize_token(std::string_view raw, std::string_view fallback) {
    const std::string redacted = common::sanitize_sensitive_text(raw);
    std::string out;
    out.reserve(std::min(redacted.size(), kMaxStageLen));
    for (unsigned char ch : redacted) {
        if (out.size() >= kMaxStageLen) break;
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

/// 清理采图标签：兼容结构化标签 `model:<model_id>|reason:<reason>`（保留 `:` 与 `|`，剥离路径/换行/控制字符并截断至 64 字符）。
std::string sanitize_tag_token(std::string_view raw, std::string_view fallback) {
    const std::string redacted = common::sanitize_sensitive_text(raw);
    std::string out;
    out.reserve(std::min(redacted.size(), kMaxTagLen));
    for (unsigned char ch : redacted) {
        if (out.size() >= kMaxTagLen) break;
        if (std::isalnum(ch) || ch == '_' || ch == '-' || ch == '.' || ch == ':' || ch == '|') {
            out.push_back(static_cast<char>(ch));
        } else if (ch == ' ' || ch == '/' || ch == '\\') {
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
    case RuntimeShotKind::WhiteLine: return "white_line";
    case RuntimeShotKind::InlandSeg: return "inland_seg";
    case RuntimeShotKind::CoastalSeg: return "coastal_seg";
    case RuntimeShotKind::Beachcombing: return "beachcombing";
    case RuntimeShotKind::Woodcut: return "woodcut";
    case RuntimeShotKind::Backpack: return "backpack";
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
    if (key == "white_line" || key == "whiteline") {
        return RuntimeShotKind::WhiteLine;
    }
    if (key == "inland_seg" || key == "inland_seg_v7") {
        return RuntimeShotKind::InlandSeg;
    }
    if (key == "coastal_seg" || key == "beach_seg") {
        return RuntimeShotKind::CoastalSeg;
    }
    if (key == "beachcombing" || key == "beachcombing_det" || key == "beachcombing_det_crop") {
        return RuntimeShotKind::Beachcombing;
    }
    if (key == "woodcut" || key == "chop_tile_seg" || key == "chop_viewgen_seg") {
        return RuntimeShotKind::Woodcut;
    }
    if (key == "backpack" || key == "backpack_item" || key == "flower_dock") {
        return RuntimeShotKind::Backpack;
    }
    return std::nullopt;
}

std::string format_structured_shot_tag(std::string_view model_id, std::string_view reason) {
    const std::string clean_model = sanitize_token(model_id, "unknown");
    const std::string clean_reason = sanitize_token(reason, "hard");
    return sanitize_tag_token("model:" + clean_model + "|reason:" + clean_reason, "model:unknown|reason:hard");
}

RuntimeShotThrottle::RuntimeShotThrottle(double window_s, std::size_t max_entries) noexcept
    : window_s_(window_s > 0.0 ? window_s : 0.0),
      max_entries_(max_entries == 0u ? kDefaultMaxEntries : max_entries) {}

bool RuntimeShotThrottle::allow_key(const std::string& key, double now_s) {
    const auto it = last_emit_s_.find(key);
    if (it != last_emit_s_.end()) {
        if (window_s_ > 0.0) {
            const double delta = now_s - it->second;
            // 时钟回拨（delta < 0）时不误卡死节流器，按新基线放行并更新时间戳
            if (delta >= 0.0 && delta < window_s_) {
                return false;
            }
        }
        it->second = now_s;
        return true;
    }
    // 仅在新键插入即将突破上限时淘汰最旧时间戳条目（同时间戳按 key 字典序破平，确保跨 STL 实现行为确定）。
    while (last_emit_s_.size() >= max_entries_) {
        auto oldest = last_emit_s_.begin();
        for (auto cur = std::next(oldest); cur != last_emit_s_.end(); ++cur) {
            if (cur->second < oldest->second ||
                (cur->second == oldest->second && cur->first < oldest->first)) {
                oldest = cur;
            }
        }
        last_emit_s_.erase(oldest);
    }
    last_emit_s_.emplace(key, now_s);
    return true;
}

bool RuntimeShotThrottle::allow(RuntimeShotKind kind, std::string_view tag, double now_s) {
    if (!std::isfinite(now_s)) return false;
    const std::string kind_name = runtime_shot_kind_name(kind);
    const std::string clean_tag = sanitize_tag_token(tag, kind_name);
    return allow_key(kind_name + "|" + clean_tag, now_s);
}

bool RuntimeShotThrottle::allow(std::string_view event, std::string_view tag, double now_s) {
    if (!std::isfinite(now_s)) return false;
    if (const auto parsed = parse_runtime_shot_kind(event); parsed.has_value()) {
        return allow(*parsed, tag, now_s);
    }
    const std::string clean_event = sanitize_token(normalize_ascii_lower(event), "event");
    const std::string clean_tag = sanitize_tag_token(tag, clean_event);
    return allow_key(clean_event + "|" + clean_tag, now_s);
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
    const std::string clean_tag = sanitize_tag_token(tag.empty() ? clean_stage : tag, event_name);

    JsonValue obj = JsonValue::object();
    obj.set("event", std::string(event_name));
    obj.set("stage", clean_stage);
    obj.set("tag", clean_tag);
    if (meta != nullptr && meta->is_object()) {
        obj.set("meta", common::sanitize_telemetry_json(*meta));
    }
    common::attach_trace_context_fields(obj);
    return std::string(common::kPrefixShot) + obj.dump();
}

bool emit_runtime_shot(TaskContext& ctx,
                       RuntimeShotKind kind,
                       std::string_view stage,
                       std::string_view tag,
                       const JsonValue* meta,
                       RuntimeShotThrottle* throttle) {
    if (!ctx.log) return false;
    const char* event_name = runtime_shot_kind_name(kind);
    const std::string effective_tag = sanitize_tag_token(tag.empty() ? stage : tag, event_name);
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

bool emit_white_line_shot(TaskContext& ctx,
                          std::string_view stage,
                          std::string_view tag,
                          const JsonValue* meta,
                          RuntimeShotThrottle* throttle) {
    return emit_runtime_shot(ctx, RuntimeShotKind::WhiteLine, stage, tag, meta, throttle);
}

} // namespace petit
