#pragma once

#include <string>
#include <string_view>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/line_route.hpp"

namespace petit {

// 上游 #707/#727 (head b706fb1e) 鱼塘贴岸水缘巡逻常数（1280x720 基准像素）。
inline constexpr double kWaterEdgeStandoffPx720 = 50.0;
inline constexpr double kWaterEdgeBandHalfPx720 = 16.0;
inline constexpr double kWaterEdgeLookaheadPx720 = 80.0;
inline constexpr double kWaterEdgePreviewPx720 = 160.0;
inline constexpr int kWaterEdgeMinWaterPx720 = 3000;
inline constexpr double kWaterEdgeMaxAttachDistPx720 = 220.0;
inline constexpr double kWaterEdgeFishAlignTolYPx720 = 55.0;
inline constexpr double kWaterEdgeSprintBrakeAheadPx720 = 230.0;
inline constexpr double kWaterEdgeSearchTurnDeg = 88.0;

// 上游 #727 显式收口的鱼塘专属瞄准/收杆调优结构体（仅内陆鱼塘传入，海岸/桥钓保持默认保守节拍）。
struct PondCastAimTuning {
    double aim_step_settle_s = 0.016;
    double direct_settle_s = 0.050;
    double response_timeout_s = 0.24;
    double cast_hold_min_s = 0.12;
    double cast_hold_max_s = 0.16;
    double recheck_retry_sleep_s = 0.030;
    double flick_chain_interval_s = 0.075;
    double flick_chain_min_wait_s = 0.036;
    double skip_zone_ttl_s = 7.0;
    double skip_zone_out_of_range_ttl_s = 4.0;
    double cancel_settle_on_red_s = 0.50;
    double cancel_settle_over_water_s = 0.80;
    double cancel_retract_timeout_s = 1.6;
    bool enhanced_local_fish_detection = true;
};

struct PondCastReelTiming {
    double confirm_timeout_s = 1.5;
    double confirm_poll_s = 0.05;
    double bite_poll_s = 0.04;
    double settle_no_toast_wait_s = 0.08;
};

// 共享默认保守节拍（海岸/桥钓基准，供单测锁定鱼塘调优不污染其他钓鱼任务）。
constexpr PondCastReelTiming default_shared_cast_reel_timing() noexcept {
    return PondCastReelTiming{
        .confirm_timeout_s = 2.2,
        .confirm_poll_s = 0.12,
        .bite_poll_s = 0.06,
        .settle_no_toast_wait_s = 0.25,
    };
}

constexpr PondCastAimTuning default_pond_cast_aim_tuning() noexcept {
    return PondCastAimTuning{};
}

constexpr PondCastReelTiming default_pond_cast_reel_timing() noexcept {
    return PondCastReelTiming{};
}

// 规范化巡逻路线来源参数："white_line"（默认）/ "water_edge"；非法值返回空串。
std::string normalize_pond_patrol_source(std::string_view raw);

// 从语义分割水域掩膜生成距水缘 standoff_px（±band_half_px）的陆地侧贴岸可行走带（原图尺寸 0/255 掩膜）。
Image build_water_edge_ribbon(Size frame_size,
                              const ImageView& water_mask,
                              double standoff_px_720 = kWaterEdgeStandoffPx720,
                              double band_half_px_720 = kWaterEdgeBandHalfPx720);

// 判断水体位于当前行进方向的左侧（-1）、右侧（+1）或无法判定（0）。
int detect_water_side(const ImageView& water_mask,
                      Size frame_size,
                      Point feet,
                      double heading_rad,
                      double standoff_px_720 = kWaterEdgeStandoffPx720);

struct WaterEdgePlanResult {
    LineObservation observation{};
    double dist_to_line_px = 0.0;
    int detected_water_side = 0;  // -1 水在左，+1 水在右，0 未知
    bool search_turn = false;     // 前方无近岸丝带时原地按锁定方向搜岸
    bool u_turn_reverse = false;  // 规划方向与锁定环塘方向相反，触发 176° 掉头
    std::string fallback_reason;  // 未命中水岸时的原因（供日志与白线回退使用）
};

// 沿水岸陆地侧等距带执行 2D Pure Pursuit 路径规划，并强制保持锁定环塘方向。
WaterEdgePlanResult observe_water_edge_route(const ImageView& frame,
                                             const ImageView& water_mask,
                                             const CoordMapper& mapper,
                                             double heading,
                                             int& locked_water_side,
                                             int preferred_side_sign = 0);

}  // namespace petit
