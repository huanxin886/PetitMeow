#pragma once

#include <string_view>

#include "petit/image.hpp"

namespace petit {

enum class AmbientLighting {
    DayDusk,
    Night,
    DeepNight,
};

// 检测整帧环境光照档位（对齐上游 PR #470 path_tile_vision.py，含雪原黄昏锚点防误切夜间）。
AmbientLighting detect_ambient_lighting_mode(const ImageView& bgr);

// 支持内置材质：urban_asphalt / retro_street / square_stone / fan_stone / multi_road / all_builtin；
// custom 支持 1–8 组以 ';' 分隔的 OpenCV HSV 范围（H-H,S-S,V-V），允许空格与 H 跨 0° 红区回绕（如 166-12）。
bool valid_paving_config(std::string_view material, std::string_view custom_hsv = {});

// 输入帧与返回的 Gray8 中心线掩膜保持输入坐标系一致；可选输出 road_mask 返回脚下连通铺路区域。
// 内部归一化至固定 720P 物理网格，消除 1080P/多分辨率形态学阈值漂移。
// seed_radius_px_720 默认 30px（严格追踪脚下路面）；离路回线恢复可放宽以搜索邻近铺路。
Image detect_paving(const ImageView& bgr,
                    Point feet,
                    std::string_view material,
                    std::string_view custom_hsv = {},
                    Image* road_mask = nullptr,
                    double seed_radius_px_720 = 30.0);

} // namespace petit
