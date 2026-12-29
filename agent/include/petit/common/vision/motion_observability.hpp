#pragma once

#include <cstdint>

#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit::common {

// 运动可观测性与位移三态裁决（严格区分「确认静止」与「低纹理/周期歧义不可观测」）。
enum class MotionVerdict {
    CaptureStale = 0,        // 抓帧内容与锚帧完全一致（帧缓冲未刷新/卡帧），绝不计入静止
    ConfirmedMoving = 1,     // 存在分布式边缘/远景/高通刚体位移实证
    ConfirmedStationary = 2, // 正向实证：双轴纹理充裕、非周期、高通原点唯一锁定且边缘比极低
    Unobservable = 3,        // 纯白雪地/单向条纹/严格周期地砖/灰区歧义，禁止误判卡死
};

// 预设前景/HUD 掩膜拓扑：统一隔离 UI 与角色躯干，绝不对地面执行硬编码 HSV 蓝水挖空。
enum class MotionMaskPreset {
    ThirdPersonWorld = 0, // 常规第三人称跑图/巡海/白线/导航
    BlueprintBuild = 1,   // 星球蓝图建造俯视视角（自动屏蔽绿/红预览框及工具栏）
    CustomMaskOnly = 2,   // 仅使用 exclude_mask 与可选归一化 ROI
};

struct MotionObservabilityConfig {
    MotionMaskPreset preset = MotionMaskPreset::ThirdPersonWorld;
    bool enable_far_band = true; // 启用顶部远景非周期参照带，破解纯雪地/周期地砖歧义
    // 可选自定义主掩膜归一化区域（仅 CustomMaskOnly 或全为正时生效），范围 [0, 1]。
    double custom_x0 = 0.0;
    double custom_y0 = 0.0;
    double custom_x1 = 0.0;
    double custom_y1 = 0.0;

    float stale_max_abs_diff = 0.15f;     // 核心网格最大灰度差低于此值判 CaptureStale
    float grad_min = 4.0f;                // 320x180 强梯度支撑集门槛
    int min_support_pixels = 60;          // 确认静止所需最小强边缘像素数
    int min_support_buckets = 4;          // 确认静止所需最小 8x6 空间分桶覆盖数
    double min_span_px_320 = 80.0;        // 确认静止所需最小支撑集空间跨度（320x180 尺度）
    double min_lambda_min = 18.0;         // 结构张量最小特征值门槛（同时拒纯白与单向条纹）
    double moving_r_edge_thresh = 0.40;   // 分布式分桶中位边缘比 >= 此值直接确认移动
    double moving_bucket_thresh = 0.35;   // 单桶中位边缘比 >= 此值记为移动桶
    double far_moving_r_edge = 0.45;      // 远景带确认移动门槛
    double still_r_edge_max = 0.22;       // 确认静止所需主通道边缘比上限
    double self_periodic_thresh = 0.72;   // 锚帧高通自相关 >= 此值判为强周期纹理
    int zncc_max_shift_320 = 20;          // 高通重叠 ZNCC 搜索半径（20 => ±80px @ 720p）
    double zncc_origin_r0_min = 0.60;     // 正向原点锁定最小高通相关系数
    double zncc_origin_margin_min = 0.18; // 正向原点锁定最小主次峰间距 (r1 - max(0, r2))
};

struct MotionEvidence {
    MotionVerdict verdict = MotionVerdict::Unobservable;
    bool frame_changed = false;
    bool main_observable = false;
    bool periodic_ambiguous = false;
    bool used_far_band_veto = false;
    bool used_sparse_landmark = false;

    int support_pixels = 0;
    int active_buckets = 0;
    int moving_buckets = 0;
    double lambda_min = 0.0;
    double span_px_320 = 0.0;

    double r_edge = 0.0;        // 8x6 空间分桶中位边缘归一化导数（核心移动/静止分离量）
    double r_edge_global = 0.0; // 全支撑集全局中位边缘归一化导数
    double far_r_edge = 0.0;    // 顶部外围远景带边缘归一化导数
    int far_support_pixels = 0;

    double self_periodicity_r = 0.0;
    double far_self_periodicity_r = 0.0;

    double zncc_dx_720 = 0.0;
    double zncc_dy_720 = 0.0;
    double zncc_r0 = 0.0;
    double zncc_r1 = 0.0;
    double zncc_r2 = 0.0;
};

// 第一性原理三态运动证据引擎（零堆分配热路径，不执行硬编码 HSV 蓝水挖空）：
// - Layer 0：抓帧陈旧/完全同帧前置拦截（CaptureStale）；
// - Layer 1：320x180 稀疏强梯度支撑集 + 2D 结构张量 λ_min + 分桶边缘比 r_edge + 外围远景带（热路径 < 0.4ms）；
// - Layer 2：仅疑似静止时执行 5x5 高通残差去暗角 + 锚帧自相关反周期 + 重叠窗高通 ZNCC 正向原点锁定。
[[nodiscard]] MotionEvidence evaluate_motion_evidence(
    const ImageView& anchor_frame,
    const ImageView& cur_frame,
    const ImageView& exclude_mask = {},
    const MotionObservabilityConfig& cfg = {}) noexcept;

// 计算掩膜区域内 4-邻域拉普拉斯绝对值的指定分位数（如 0.85），用于卡通/稀疏边缘画风下替代易归零的中位数。
[[nodiscard]] double masked_laplacian_abs_percentile(const ImageView& gray,
                                                     const ImageView& mask,
                                                     double quantile = 0.85) noexcept;

// 顺序三态静止守卫（支持冻结起始锚帧跨过纯雪地/周期砖盲区，避免单步刷新锚帧丢弃长基线位移）。
class SequentialMotionGuard {
public:
    explicit SequentialMotionGuard(int confirm_stationary_ticks = 3,
                                   double min_sample_dt_s = 0.35,
                                   double max_unobservable_anchor_age_s = 6.0,
                                   MotionObservabilityConfig cfg = {}) noexcept
        : confirm_ticks_(confirm_stationary_ticks > 0 ? confirm_stationary_ticks : 1),
          min_sample_dt_s_(min_sample_dt_s > 0.0 ? min_sample_dt_s : 0.1),
          max_unobs_age_s_(max_unobservable_anchor_age_s > 0.5 ? max_unobservable_anchor_age_s : 2.0),
          cfg_(cfg) {}

    void reset() noexcept {
        anchor_ = {};
        anchor_time_s_ = 0.0;
        has_anchor_ = false;
        stationary_streak_ = 0;
        unobservable_elapsed_s_ = 0.0;
        last_evidence_ = {};
    }

    // 输入一帧与推杆状态；仅在连续 confirm_ticks_ 拍正向确认 ConfirmedStationary 时返回 true。
    // 遇到 CaptureStale 或 Unobservable 时严格保持起始 anchor_ 不刷新（拉长基线等待边界地标进入视野）。
    bool observe(bool commanding_move,
                 const ImageView& frame,
                 double now_s,
                 const ImageView& exclude_mask = {}) noexcept;

    [[nodiscard]] bool is_stalled() const noexcept { return stationary_streak_ >= confirm_ticks_; }
    [[nodiscard]] int stationary_streak() const noexcept { return stationary_streak_; }
    [[nodiscard]] double unobservable_elapsed_s() const noexcept { return unobservable_elapsed_s_; }
    [[nodiscard]] bool unobservable_timed_out() const noexcept {
        return unobservable_elapsed_s_ >= max_unobs_age_s_;
    }
    [[nodiscard]] const MotionEvidence& last_evidence() const noexcept { return last_evidence_; }

private:
    int confirm_ticks_ = 3;
    double min_sample_dt_s_ = 0.35;
    double max_unobs_age_s_ = 6.0;
    MotionObservabilityConfig cfg_{};

    Image anchor_{};
    double anchor_time_s_ = 0.0;
    bool has_anchor_ = false;
    int stationary_streak_ = 0;
    double unobservable_elapsed_s_ = 0.0;
    MotionEvidence last_evidence_{};
};

} // namespace petit::common
