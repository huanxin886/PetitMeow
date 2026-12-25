#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "petit/image.hpp"

namespace petit {

// 64x36 紧凑灰度缩略图（零堆分配，提取耗时 < 0.1ms），供帧间运动门控与静态/直行分割复用共享。
struct FrameThumb64x36 {
    static constexpr int kWidth = 64;
    static constexpr int kHeight = 36;
    static constexpr std::size_t kPixels = static_cast<std::size_t>(kWidth * kHeight);

    std::array<std::uint8_t, kPixels> luma{};
    bool valid = false;
};

// 帧间运动度量结果（核心非 HUD 区域 MAD + 1D 投影估算的缩略图级平移量）。
struct FrameMotionSample {
    bool valid = false;
    double mad = 255.0;
    double shift_x_thumb = 0.0;
    double shift_y_thumb = 0.0;

    [[nodiscard]] double shift_mag_thumb() const noexcept;
};

// 静态/直行分割复用策略（安全上限严格 <= 4 帧，配合锚帧累计 MAD/平移量与时效硬门禁防卡墙）。
struct SegReuseConfig {
    static constexpr int kHardMaxConsecutiveReuses = 4;

    int max_consecutive_reuses = 3;   // 允许连续复用的最大帧数（内部硬钳制至 [1, 4]）
    double max_mad = 5.5;             // 相对锚帧核心非 HUD 区最大允许 MAD
    double max_shift_thumb_px = 1.5;  // 相对锚帧最大允许缩略图平移量（~30px@720p）
    double max_age_s = 0.45;          // 相对锚帧最大允许复用时间跨度（秒）
};

struct SegReuseDecision {
    bool can_reuse = false;
    double mad_vs_anchor = 255.0;
    double shift_vs_anchor = 0.0;
    int consecutive_reuses = 0;
    const char* reason = "uninitialized";
};

// 水域掩码内经典 CV 鱼影初筛参数（基于 160x90 带掩膜积分图局部对比度 + 连通团块响应，耗时 < 0.3ms）。
// 默认阈值经 140 张真实游戏截图（fish_det_eval.json）标定，宁保守不漏鱼，且调用方必须配备 <= 1.2s 全量 fish_det 兜底。
struct WaterFishCandidateConfig {
    int min_water_pixels = 16;             // 160x90 网格下最少有效水域像素（低于此值判无水域）
    int narrow_water_passthrough_px = 140; // 极窄水面（<1% 画面）保守放行防漏近岸狭缝鱼
    int min_blob_pixels = 2;               // 160x90 网格下最小鱼影连通团块面积（~128px@720p）
    double dark_contrast_thr = 14.0;       // 暗鱼影相对周围水域外环的亮度低谷门限（按背景亮度自适应缩放）
    double bright_contrast_thr = 48.0;     // 强发光/亮青鱼影相对周围水域外环的非白浪亮度高峰门限（避开普通水波反光）
    double warm_contrast_thr = 42.0;       // 金鱼/橙黄鱼影相对周围水域外环的 (R-B) 暖度突跃门限
    double strong_peak_scale = 1.20;       // 连通块内峰值对比需达到的倍率（过滤微弱水波纹）
    double motion_contrast_thr = 18.0;     // 可选帧间运动差分局部突跃门限（仅当提供上一帧且画面平稳时生效）
    double max_global_motion_mad = 5.0;    // 允许启用帧间局部运动差分的最大整帧背景 MAD
};

struct WaterFishCandidateResult {
    bool has_candidate = false;
    int water_pixels = 0;
    int candidate_pixels = 0;
    int max_blob_pixels = 0;
    double peak_dark_contrast = 0.0;
    double peak_bright_contrast = 0.0;
    double peak_warm_contrast = 0.0;
    double peak_motion_contrast = 0.0;
};

// L1 帧间运动门控与经典 CV 鱼影/目标级联漏斗（纯只读、零触控、热路径零堆分配）。
class FrameMotionGate {
public:
    // 提取 64x36 紧凑灰度缩略图（< 0.1ms，支持 BGR24/BGRA32/Gray8）。
    [[nodiscard]] static FrameThumb64x36 extract_thumb_64x36(const ImageView& frame_bgr) noexcept;

    // 比较两张 64x36 缩略图的核心非 HUD 区域 MAD 与 1D 积分投影平移量。
    [[nodiscard]] static FrameMotionSample compare_thumbs(const FrameThumb64x36& prev,
                                                          const FrameThumb64x36& cur) noexcept;

    // 便捷接口：在给定掩膜有效区内（单通道 320x180 或任意尺寸）计算两帧的局部区域 MAD（供赶海沙滩静止跳过使用）。
    [[nodiscard]] static double masked_thumb_mad(const FrameThumb64x36& prev,
                                                 const FrameThumb64x36& cur,
                                                 const ImageView& region_mask_small,
                                                 int* out_masked_cells = nullptr) noexcept;

    // 水域掩码内鱼影初筛详细接口（< 0.3ms）：综合暗斑/亮斑/暖色发光斑连通响应与可选帧间局部运动差分。
    // 当 frame_bgr 或 water_mask_small 为空时安全降级（空水域返回 false；非法图像保守返回 true 防漏鱼）。
    [[nodiscard]] static WaterFishCandidateResult check_water_fish_candidate(
        const ImageView& frame_bgr,
        const ImageView& water_mask_small,
        const ImageView* prev_frame_bgr = nullptr,
        const WaterFishCandidateConfig& cfg = {}) noexcept;

    // 水域掩码内鱼影初筛布尔快捷入口。
    [[nodiscard]] static bool has_water_fish_candidate(
        const ImageView& frame_bgr,
        const ImageView& water_mask_small,
        const ImageView* prev_frame_bgr = nullptr,
        const WaterFishCandidateConfig& cfg = {}) noexcept {
        return check_water_fish_candidate(frame_bgr, water_mask_small, prev_frame_bgr, cfg).has_candidate;
    }

    // 清空分割复用锚帧与连跳计数（转向、掉头、脱困、交互、卡滞或越界时必须立即调用）。
    void invalidate() noexcept;

    // 评估当前帧是否可安全复用锚帧分割结果；不通过时仅在动作突变或未命中时由调用方刷新锚帧。
    [[nodiscard]] SegReuseDecision evaluate_seg_reuse(const FrameThumb64x36& cur_thumb,
                                                      double now_s,
                                                      bool allow_reuse_this_tick,
                                                      const SegReuseConfig& cfg = {}) noexcept;

    // 在真实运行完本帧分割模型后提交新锚帧，重置连续复用计数。
    void commit_fresh_seg(const FrameThumb64x36& anchor_thumb, double now_s) noexcept;

    // 确认本拍复用分割结果后递增连续复用计数。
    void record_reused_tick() noexcept;

    [[nodiscard]] bool has_anchor() const noexcept { return has_anchor_; }
    [[nodiscard]] int consecutive_reuses() const noexcept { return consecutive_reuses_; }
    [[nodiscard]] const FrameThumb64x36& anchor_thumb() const noexcept { return anchor_thumb_; }
    [[nodiscard]] double anchor_time_s() const noexcept { return anchor_time_s_; }

    // 周期全量检测兜底计时器（例如 <= 1.2s 强制跑一次全量 fish_det 或赶海 beachcombing_det，保证零长期漏检）。
    [[nodiscard]] bool is_full_detect_due(double now_s, double fallback_interval_s = 1.2) const noexcept;
    void mark_full_detect_ran(double now_s) noexcept;
    void reset_full_detect_timer() noexcept;

private:
    FrameThumb64x36 anchor_thumb_{};
    bool has_anchor_ = false;
    double anchor_time_s_ = -1e9;
    int consecutive_reuses_ = 0;
    double last_full_detect_s_ = -1e9;
};

} // namespace petit
