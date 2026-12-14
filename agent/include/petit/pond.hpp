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

// 内陆鱼塘单帧场景分割：优先使用 inland_seg.onnx（同帧输出白线+水域），未加载或水域不足时回退 segment_river_water。
struct PondSceneSegment {
    Image white_line_mask;      // 原图尺寸白线掩膜（模型未就绪时为空）
    RiverSegmentResult water;   // 统一水域结果（mask_small 为 320x180）
    Image hud_valid;
    Size size{};
    bool from_onnx = false;
    int water_px = 0;           // 原图尺度有效水域像素数
};

PondSceneSegment segment_pond_scene(const ImageView& frame,
                                    const CoordMapper& mapper,
                                    const InlandSegmenterAI* inland_seg = nullptr,
                                    bool allow_onnx = true);

// 单岸跨越校验：从脚下到目标点仅允许进入水面一次（拒绝水->陆->水），且首段入水前陆地跨度
// land_span_px_720 > 180.0 时判半岛隔离拒绝跨塘抛竿。
bool pond_has_single_shore(const ImageView& water, Size frame, Point feet, Point target, double scale);

// 结合 water_mask 质心与目标方位，估算瞄准取消/失线后朝向水线靠岸的重定朝向提示（屏幕弧度，+Y 向下）。
std::optional<double> infer_pond_cancel_hint(const ImageView& water_mask,
                                             Size frame,
                                             Point feet,
                                             std::optional<Point> target = std::nullopt);

// 水上真实红白浮漂 4 正交边围水联合校验：
// 56px 环水 >= 0.52、上下左右 4 正交扇区均 >= 0.22、48x48 白色浮帽 >= 40 px (S<=70 && V>=155)、
// 面积 area_720 in [35, 380]、剔除角色 78px 半径。
std::vector<Point> find_inland_red_white_bobber(const ImageView& frame,
                                                const ImageView& water_mask,
                                                const CoordMapper& mapper,
                                                Point feet,
                                                std::optional<Point> landing_hint = std::nullopt,
                                                double search_radius_720 = 0.0);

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
