#pragma once

#include "petit/image.hpp"

namespace petit {

/// 保护耕土走廊并可选扣除砖路/白线路基掩膜后的有效水域掩膜。
///
/// 当 `neural_soil_mask` 有效面积达到 >= 600px@720p 时，在 480x270 尺度识别高耕土置信走廊
/// （直接耕土重合，或位于 21x21 椭圆闭运算走廊内且满足对侧耕土夹心或 15x15 局部耕土密度 >= 30%），
/// 解除走廊内伪水误检；若提供 `road_mask`，再对其 3x3 膨胀后从水掩膜扣除。
/// `out_w`/`out_h` 为 0 时沿用 `water_mask` 原始尺寸。
Image build_soil_protected_water_mask(const ImageView& water_mask,
                                      const ImageView& neural_soil_mask,
                                      const ImageView& road_mask = {},
                                      int out_w = 0,
                                      int out_h = 0);

inline Image build_soil_protected_water_mask(const ImageView& water_mask,
                                             const ImageView& neural_soil_mask,
                                             int out_w,
                                             int out_h) {
    return build_soil_protected_water_mask(water_mask, neural_soil_mask, ImageView{}, out_w, out_h);
}

}  // namespace petit
