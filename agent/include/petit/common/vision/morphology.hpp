#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace petit::common {

// L0 轻量单通道灰度图视图与缓冲区：使形态学与连通域算法完全独立于 petit_core::Image。
struct GrayView {
    const std::uint8_t* data = nullptr;
    int width = 0;
    int height = 0;
    int stride = 0;

    bool empty() const noexcept {
        return data == nullptr || width <= 0 || height <= 0 || stride < width;
    }

    const std::uint8_t* row(int y) const noexcept {
        return data + static_cast<std::size_t>(y) * static_cast<std::size_t>(stride);
    }
};

struct GrayBuffer {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> data;

    GrayBuffer() = default;
    GrayBuffer(int w, int h, std::uint8_t fill = 0)
        : width(w > 0 ? w : 0),
          height(h > 0 ? h : 0),
          data(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), fill) {}

    bool empty() const noexcept { return width <= 0 || height <= 0 || data.empty(); }
    int stride() const noexcept { return width; }

    std::uint8_t* row(int y) noexcept {
        return data.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
    }
    const std::uint8_t* row(int y) const noexcept {
        return data.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
    }

    GrayView view() const noexcept {
        return GrayView{data.empty() ? nullptr : data.data(), width, height, width};
    }
};

// O(W*H) 可分离单调队列矩形灰度形态学（兼容二值掩码 0/255 与一般灰度图），
// 半径 rx/ry 对应核尺寸 (2*rx+1) x (2*ry+1)，运行时间与核半径无关。
GrayBuffer erode_rect(const GrayView& src, int rx, int ry);
GrayBuffer dilate_rect(const GrayView& src, int rx, int ry);
GrayBuffer open_rect(const GrayView& src, int rx, int ry);
GrayBuffer close_rect(const GrayView& src, int rx, int ry);

inline GrayBuffer erode_rect(const GrayView& src, int radius) {
    return erode_rect(src, radius, radius);
}

inline GrayBuffer dilate_rect(const GrayView& src, int radius) {
    return dilate_rect(src, radius, radius);
}

inline GrayBuffer open_rect(const GrayView& src, int radius) {
    return open_rect(src, radius, radius);
}

inline GrayBuffer close_rect(const GrayView& src, int radius) {
    return close_rect(src, radius, radius);
}

} // namespace petit::common
