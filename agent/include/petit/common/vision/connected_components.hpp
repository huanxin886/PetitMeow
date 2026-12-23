#pragma once

#include <cstdint>
#include <vector>

#include "petit/common/vision/morphology.hpp"

namespace petit::common {

enum class Connectivity : std::uint8_t {
    Four = 4,
    Eight = 8,
};

struct ConnectedComponent {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    int area = 0;
    double cx = 0.0;
    double cy = 0.0;
};

// 统一二值掩码连通域 BFS（支持 4/8 邻域，输出各连通块外接框、面积与质心；可选输出逐像素标签图）。
std::vector<ConnectedComponent> find_connected_components(
    const GrayView& binary_mask,
    Connectivity conn = Connectivity::Eight,
    std::vector<std::int32_t>* out_labels = nullptr);

} // namespace petit::common
