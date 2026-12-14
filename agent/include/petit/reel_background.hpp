#pragma once

#include <cstdint>
#include <deque>
#include <optional>

#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit {

// 已对齐至当前帧的膨胀静态红度背景基线，用于 RedLineDetector 逐像素扣除静态红建筑/夕阳干扰。
struct AlignedReelBackground {
    Image bg_red; // Gray8，ROI 内 max(0, R - max(G, B)) 的对齐膨胀基线
    Image bg_rg;  // Gray8，ROI 内 max(0, R - G) 的对齐膨胀基线（兼顾青水紫红线）
    Rect bounds{};
    int min_delta_red = 28;
};

// 相机相位对齐的双时刻像素级静态红度背景差分模型（对齐上游 PR #482 ReelBackgroundModel）。
//
// 原理：
// - 在 1/4 降采样灰度图上通过 Hann 相位相关对齐镜头平移，对跨越 >=0.30s 的非红安全帧取逐像素
//   min(aligned_old, latest) + 椭圆膨胀，兼顾 R-max(G,B) 与青水紫红 R-G 双通道；
// - 静态红木栈桥/红门柱/粉沙滩在两帧均为红 -> 留在基线中被逐像素扣除；
// - 从白/黄变红的真实鱼线在至少一侧快照为非红 -> min ≈ 0 -> 保留完整 delta-Redness 信号；
// - 低纹理/低置信/大镜头跳变时保守 fail-open 返回 nullopt，自动回退单帧检测与静态线段屏蔽。
class ReelBackgroundModel {
public:
    static constexpr int kSubsample = 4;
    static constexpr double kObserveIntervalS = 0.16;
    static constexpr double kMinSpanS = 0.30;
    static constexpr int kDilateKsize720 = 9;
    static constexpr double kMinPhaseResponse = 0.15;
    static constexpr int kMaxShiftX720 = 120;
    static constexpr int kMaxShiftY720 = 90;
    static constexpr int kMinDeltaRed = 28;
    static constexpr std::size_t kMaxHistory = 16;

    explicit ReelBackgroundModel(Rect bounds = {}, double scale = 1.0);

    void set_bounds(Rect bounds, double scale = 1.0);
    void reset();

    // 录入一帧非红线安全画面并刷新双时刻静态红度基线；节流间隔内或无效帧返回 false。
    bool observe_safe(double ts_s, const ImageView& frame);

    // 将锁定基线按相位相关平移对齐到当前帧；低置信、无基线或大跳变时 fail-open 返回 std::nullopt。
    std::optional<AlignedReelBackground> aligned_bg(const ImageView& frame);

    bool has_baseline() const noexcept { return locked_bg_.has_value(); }
    Point last_shift() const noexcept { return last_shift_; }
    double last_response() const noexcept { return last_response_; }
    Rect bounds() const noexcept { return bounds_; }
    double scale() const noexcept { return scale_; }
    int min_delta_red() const noexcept { return kMinDeltaRed; }

    // 零填充整像素平移（out(x, y) = img(x - dx, y - dy)）与精确椭圆核灰度最大膨胀。
    static Image shift_gray8(const ImageView& img, int dx, int dy);
    static Image dilate_gray8_ellipse(const ImageView& src, int ksize);

private:
    struct HistoryEntry {
        double ts_s = 0.0;
        Image small_gray;
        Image red_pos;
        Image rg_pos;
    };

    struct LockedBaseline {
        Image ref_small;
        Image dil_red;
        Image dil_rg;
    };

    bool valid_frame(const ImageView& frame) const noexcept;
    Image extract_small_gray(const ImageView& frame) const;
    void extract_red_maps(const ImageView& frame, Image& out_red_pos, Image& out_rg_pos) const;
    bool align_shift(const ImageView& src_small,
                     const ImageView& dst_small,
                     int& out_dx,
                     int& out_dy,
                     double& out_resp) const;

    Rect bounds_{};
    double scale_ = 1.0;
    int sw_ = 16;
    int sh_ = 16;
    std::deque<HistoryEntry> history_;
    std::optional<LockedBaseline> locked_bg_;
    double last_observe_ts_ = -1e9;
    Point last_shift_{0, 0};
    double last_response_ = 0.0;
};

} // namespace petit
