#include "petit/frame_stamp.hpp"

#include "petit/json_lite.hpp"

#include <cstdio>

namespace petit {

FrameStamp parse_frame_stamp_json(std::string_view json) {
    if (json.empty()) return FrameStamp::unknown();
    auto parsed = parse_json(json);
    if (!parsed.ok() || !parsed.value.is_object()) {
        return FrameStamp::unknown();
    }
    const JsonValue& root = parsed.value;

    const JsonValue* obj = &root;
    if (const JsonValue* nested = root.find("frame_stamp"); nested && nested->is_object()) {
        obj = nested;
    }

    const JsonValue* ver_v = obj->find("frame_stamp_v");
    if (!ver_v) ver_v = obj->find("protocol_version");
    if (!ver_v || !ver_v->is_number()) {
        return FrameStamp::unknown();
    }

    const auto version = ver_v->as_int(0);
    if (version < static_cast<std::int64_t>(kFrameStampProtocolVersion)) {
        return FrameStamp::unknown();
    }

    FrameStamp stamp{};
    stamp.protocol_version = static_cast<std::uint32_t>(version);
    if (const JsonValue* g = obj->find("generation"); g && g->is_number()) {
        stamp.generation = g->as_int64(-1);
    }
    if (const JsonValue* m = obj->find("monotonic_ns"); m && m->is_number()) {
        stamp.monotonic_ns = m->as_int64(-1);
    }
    if (const JsonValue* s = obj->find("frame_seq"); s && s->is_number()) {
        stamp.frame_seq = s->as_int64(-1);
    }
    if (const JsonValue* b = obj->find("blank_seeded"); b && b->is_bool()) {
        stamp.blank_seeded = b->as_bool(false);
    }

    // 协议号存在但缺少核心时间戳时按未知处理，避免将不完整载荷误判为有效新帧。
    if (stamp.monotonic_ns < 0) {
        return FrameStamp::unknown();
    }
    return stamp;
}

std::string serialize_frame_stamp_json(const FrameStamp& stamp) {
    char buf[192];
    const int n = std::snprintf(
        buf, sizeof(buf),
        "{\"frame_stamp_v\":%u,\"generation\":%lld,\"monotonic_ns\":%lld,"
        "\"frame_seq\":%lld,\"blank_seeded\":%s}",
        stamp.protocol_version,
        static_cast<long long>(stamp.generation),
        static_cast<long long>(stamp.monotonic_ns),
        static_cast<long long>(stamp.frame_seq),
        stamp.blank_seeded ? "true" : "false");
    if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(buf)) {
        return "{}";
    }
    return std::string(buf, static_cast<std::size_t>(n));
}

FrameFreshnessVerdict evaluate_frame_freshness(
    const FrameStamp& stamp,
    std::int64_t now_monotonic_ns,
    const FrameFreshnessPolicy& policy) {
    FrameFreshnessVerdict out{};
    if (!stamp.is_known()) {
        out.status = FrameFreshness::Unknown;
        return out;
    }
    if (policy.reject_blank_seeded && stamp.blank_seeded) {
        out.status = FrameFreshness::BlankSeeded;
        return out;
    }
    if (policy.min_generation >= 0 && stamp.generation >= 0 &&
        stamp.generation < policy.min_generation) {
        out.status = FrameFreshness::StaleGeneration;
        return out;
    }
    if (now_monotonic_ns >= 0) {
        const std::int64_t age = now_monotonic_ns - stamp.monotonic_ns;
        out.age_ns = age >= 0 ? age : 0;
        if (policy.max_age_ns > 0 && age > policy.max_age_ns) {
            out.status = FrameFreshness::StaleAge;
            return out;
        }
    }
    out.status = FrameFreshness::Fresh;
    return out;
}

const char* frame_freshness_name(FrameFreshness status) noexcept {
    switch (status) {
    case FrameFreshness::Fresh: return "fresh";
    case FrameFreshness::Unknown: return "unknown";
    case FrameFreshness::StaleAge: return "stale_age";
    case FrameFreshness::StaleGeneration: return "stale_generation";
    case FrameFreshness::BlankSeeded: return "blank_seeded";
    }
    return "unknown";
}

}  // namespace petit
