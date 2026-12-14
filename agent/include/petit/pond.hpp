#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/tasks_v2.hpp"

namespace petit {

struct PondFishingConfig {
    PatrolFishingConfig fishing{};
    std::string route_material = "white_line";
    std::string custom_hsv;
    int sunrise = 420;                       // UTC+8 日出分钟（默认 07:00）
    int sunset = 960;                        // UTC+8 日落分钟（默认 16:00）
    std::int64_t now_epoch_sec_override = 0; // 仅离线单测注入，0 使用系统当前时间
    std::string error;

    static PondFishingConfig from_json(std::string_view json);
};

PatrolFishingResult run_pond_fishing(TaskContext& ctx, const PondFishingConfig& cfg);

namespace detail {

// 单岸跨越校验：从脚下到目标点仅允许进入水面一次，遇到陆桥/隔岸再见干地直接拒绝。
bool pond_has_single_shore(const ImageView& water, Size frame, Point feet, Point target, double scale);

// 双帧无歧义同品质鱼影匹配。
std::optional<FishShadow> match_pond_fish(const FishShadow& target,
                                          const std::vector<FishShadow>& candidates,
                                          double radius);

bool active_pond_float(TaskContext& ctx, const ImageView& frame, Point expected);

enum class PondReelOutcome { Caught, Miss, Stamina, Stopped, CaptureFailed };
PondReelOutcome reel_pond_cast(TaskContext& ctx,
                               const PatrolFishingConfig& cfg,
                               IlluminantCache& illuminant,
                               PatrolFishingResult& result,
                               double& last_call_check_s,
                               double deadline,
                               Point bobber,
                               bool gold,
                               const std::string& session_id,
                               double session_start_s,
                               int& escaped,
                               int& timeouts);

} // namespace detail
} // namespace petit
