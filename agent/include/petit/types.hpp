#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "petit/common/math/stats.hpp"
#include "petit/common/runtime/error.hpp"

namespace petit {

struct Point {
    int x = 0;
    int y = 0;

    bool operator==(const Point& other) const = default;
};

struct Size {
    int width = 0;
    int height = 0;

    bool empty() const { return width <= 0 || height <= 0; }
    bool operator==(const Size& other) const = default;
};

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    bool empty() const { return w <= 0 || h <= 0; }
    int right() const { return x + w; }
    int bottom() const { return y + h; }
    int area() const { return empty() ? 0 : w * h; }
    Point center() const { return {x + w / 2, y + h / 2}; }

    Rect clamped(int max_w, int max_h) const {
        if (max_w <= 0 || max_h <= 0) {
            return {};
        }
        const int x0 = std::clamp(x, 0, max_w);
        const int y0 = std::clamp(y, 0, max_h);
        const int x1 = static_cast<int>(std::clamp<std::int64_t>(
            static_cast<std::int64_t>(x) + static_cast<std::int64_t>(std::max(0, w)), 0, max_w));
        const int y1 = static_cast<int>(std::clamp<std::int64_t>(
            static_cast<std::int64_t>(y) + static_cast<std::int64_t>(std::max(0, h)), 0, max_h));
        return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
    }

    bool operator==(const Rect& other) const = default;
};

struct Insets {
    int left = 0;
    int top = 0;
    int right = 0;
    int bottom = 0;

    bool operator==(const Insets& other) const = default;
};

struct Segment {
    int x1 = 0;
    int y1 = 0;
    int x2 = 0;
    int y2 = 0;

    double length() const {
        return std::hypot(static_cast<double>(x2 - x1), static_cast<double>(y2 - y1));
    }

    bool operator==(const Segment& other) const = default;
};

struct OcrHit {
    std::string text;
    Rect box;
    double score = 1.0;
};

// OCR 识别模式选项（置于底层 petit_common，供感知缓存、任务接口与适配器层共享且保持四层零向上引用）：
// - only_rec=true：跳过 DBNet 检测直接送入 rec 识别（仅用于紧致单行 ROI，端侧可省约 82% 检测耗时）；
// - model：可选指定 `resource/model/ocr/<model>` 子目录（默认空沿用默认 ocr 目录，预留双模分流）。
struct OcrOptions {
    bool only_rec = false;
    std::string_view model{};

    bool operator==(const OcrOptions& other) const = default;
};

struct Vec3f {
    double b = 0.0;
    double g = 0.0;
    double r = 0.0;
};

// 安全线性百分位（与 numpy.percentile 默认 linear 语义一致）。
inline double percentile(std::vector<double> values, double q) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const double clamped = std::clamp(q, 0.0, 100.0);
    const double pos = (clamped / 100.0) * static_cast<double>(values.size() - 1);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = static_cast<std::size_t>(std::ceil(pos));
    if (lo == hi) {
        return values[lo];
    }
    const double frac = pos - static_cast<double>(lo);
    return values[lo] + (values[hi] - values[lo]) * frac;
}

inline double median(std::vector<double> values) {
    return common::median_small(values);
}

// Result<T> 与 ErrorCode 已统一定义于 petit/common/runtime/error.hpp（由本头文件转导出）。

} // namespace petit
