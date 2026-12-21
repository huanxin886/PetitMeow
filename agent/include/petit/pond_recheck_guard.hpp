#pragma once

#include <functional>
#include <optional>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/image.hpp"
#include "petit/tasks_v2.hpp"

namespace petit {

// 对齐上游 PR #805 (74bdfdaf)：落点复核微调 (CenterRecheck) 与甩狙 (FlickCast) 共享的防脱钩与连抛提速参数。
struct PondRecheckEscapeConfig {
    double check_after_s = 2.6;          // 常规鱼影逃逸检测起始时刻
    double empty_check_after_s = 4.2;    // 全空检测起始时刻（防日落/水纹瞬时遮挡误收竿）
    double stale_check_after_s = 4.5;    // 常规目标超时收窄半径的起始时刻（金鱼豁免）
    double check_interval_s = 0.4;       // 鱼影采样间隔
    double check_radius_720 = 140.0;     // 常规逃逸判定半径（兼远端伪浮漂过滤阈值）
    double stale_radius_720 = 165.0;     // 超时后放宽/复核半径
    double bobber_static_tol_720 = 30.0; // 连续 2 帧静止浮漂锚定容差
    double drop_fallback_dist_720 = 45.0;// 锚定浮漂偏离落点 >45px 时同步以落点补查水波纹
    int miss_streak = 3;                 // 连续鱼影远离帧数阈值（金鱼 +1）
    int empty_miss_streak = 4;           // 连续空检帧数阈值
    int min_water_px = 2000;             // 水域分割有效像素下限
    double weak_recheck_conf_fish = 0.22;// 收竿前新帧弱鱼影兜底置信度
};

// 检测浮漂/落点周围水域内的浅蓝/青白水波纹弧段（帧间监测，用于防提前收竿保护）。
bool detect_pond_bobber_ripple(const ImageView& frame,
                               const ImageView& water_mask,
                               Point center,
                               double scale = 1.0) noexcept;

// 计算 PR #805 鱼塘原地连抛二次复核等待时长：
// CenterRecheck 与 FlickCast 统一按扫描耗时动态缩短至 [0.036s, 0.075s]，其余策略维持 0.120s 保守等待。
double compute_pond_chain_recheck_delay_s(double scan_elapsed_s, CastStrategy strategy) noexcept;

// PR #805 统一防脱钩保护状态机（CenterRecheck 与 FlickCast 共用，无策略门控差异）：
// 1. 过滤重复帧（抽样中区像素完全一致跳过，排除 HUD/时钟干扰）
// 2. 帧间浅蓝水波纹监测 + 首圈落水飞溅过滤 + 重叠波纹近鱼保护
// 3. 忽略偏离落点过远的伪浮漂候选，连续 2 帧静止浮漂锚定后清零误判计数
// 4. 收竿前新帧二次复核（pending_escape）与弱鱼影兜底
// 5. 金鱼目标豁免 stale 收窄且 miss_streak + 1
class PondRecheckEscapeGuard {
public:
    using SegmentFn = std::function<std::pair<Image, int>(const ImageView&)>;
    using DetectBobberFn = std::function<std::optional<Point>(const ImageView&, const ImageView&)>;
    using DetectFishFn = std::function<std::vector<FishShadow>(const ImageView&, const ImageView&)>;

    PondRecheckEscapeGuard(Point drop_xy,
                           bool gold_target,
                           double scale = 1.0,
                           PondRecheckEscapeConfig cfg = {});

    // 弹窗清除等中断恢复调用：重置连续远离计数，但保留本竿已观测到的水波纹保护状态。
    void reset_for_interrupt() noexcept;

    // 评估当前等咬帧是否应触发提前收竿补抛（返回 true 表示确认逃逸应提前收竿）。
    bool check(const ImageView& frame,
               double now_s,
               double bite_start_s,
               const SegmentFn& segment_fn,
               const DetectBobberFn& detect_bobber_fn,
               const DetectFishFn& detect_fish_fn,
               const DetectFishFn& detect_weak_fish_fn = {});

    bool ripple_protected() const noexcept { return ripple_seen_; }
    std::optional<Point> anchored_bobber() const noexcept { return anchored_bobber_xy_; }
    bool pending_escape() const noexcept { return pending_escape_; }

private:
    bool probe_contact_ripple(const ImageView& frame, const ImageView& water, double elapsed_s) noexcept;
    bool is_duplicate_view(const ImageView& frame);
    bool defer_escape(bool ready) noexcept;

    Point drop_xy_{};
    bool gold_target_ = false;
    double scale_ = 1.0;
    PondRecheckEscapeConfig cfg_{};

    bool ripple_seen_ = false;
    bool landing_ring_ = false;
    bool splash_seen_ = false;
    bool pending_escape_ = false;
    double next_check_at_ = 0.0;
    double next_ripple_at_ = 0.25;
    double water_at_ = -1e9;
    Image recent_water_;
    int recent_water_px_ = 0;

    std::optional<Point> anchored_bobber_xy_;
    std::optional<Point> pending_bobber_xy_;
    int no_fish_streak_ = 0;
    int empty_streak_ = 0;
    std::vector<std::uint8_t> prev_view_sig_;
};

} // namespace petit
