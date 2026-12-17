#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace petit {

inline constexpr std::uint32_t kFrameStampProtocolVersion = 1u;

struct FrameStamp {
    std::uint32_t protocol_version = 0u;  // 0 = 未知（旧端缺字段）
    std::int64_t generation = -1;         // < 0 = 未知
    std::int64_t monotonic_ns = -1;       // < 0 = 未知
    std::int64_t frame_seq = -1;          // < 0 = 未知
    bool blank_seeded = false;

    bool is_known() const noexcept {
        return protocol_version >= kFrameStampProtocolVersion && monotonic_ns >= 0;
    }

    static FrameStamp unknown() noexcept { return FrameStamp{}; }
};

enum class FrameFreshness {
    Fresh,
    Unknown,
    StaleAge,
    StaleGeneration,
    BlankSeeded,
};

struct FrameFreshnessPolicy {
    std::int64_t max_age_ns = 0;       // <= 0 表示不做帧龄拒绝
    std::int64_t min_generation = -1;  // < 0 表示不做代次拒绝
    bool reject_blank_seeded = true;
};

struct FrameFreshnessVerdict {
    FrameFreshness status = FrameFreshness::Unknown;
    std::int64_t age_ns = -1;

    bool accepted() const noexcept {
        return status == FrameFreshness::Fresh || status == FrameFreshness::Unknown;
    }
};

// 解析跨桥帧代次 JSON（支持顶层或嵌套字段）；旧端缺字段、非法 JSON 或 version=0 一律返回未知，绝不崩溃。
FrameStamp parse_frame_stamp_json(std::string_view json);

// 序列化版本化 FrameStamp JSON。
std::string serialize_frame_stamp_json(const FrameStamp& stamp);

// 判定帧新鲜度：未知帧向后兼容放行；超龄、旧代次或空白占位帧返回明确拒绝原因。
FrameFreshnessVerdict evaluate_frame_freshness(
    const FrameStamp& stamp,
    std::int64_t now_monotonic_ns,
    const FrameFreshnessPolicy& policy);

const char* frame_freshness_name(FrameFreshness status) noexcept;

}  // namespace petit
