#pragma once

#include <memory>
#include <thread>

#include "petit/common/runtime/task_profile.hpp"

namespace petit {

// 砍树点视觉过滤、两帧复核追踪、身后晚露补砍与拐角脚下白线锚定热更新配置（对应 woodcutting.json:chop_tile）。
// 纯 POD 布局，供热路径函数直接按值/常引用读取，严禁在逐像素或逐候选循环内执行 JSON 解析。
struct ChopTileTuningProfile {
    int task_min_area_px_720 = 1200;
    int task_partial_min_area_px_720 = 450;
    int task_partial_min_side_px_720 = 22;
    double task_partial_min_fill = 0.45;
    int task_ai_partial_min_area_px_720 = 280;
    int task_ai_partial_min_side_px_720 = 16;
    double task_ai_partial_min_fill = 0.36;
    int task_ai_trust_area_px_720 = 650;
    double task_partial_max_dy_720 = 80.0;
    double task_max_box_w_720 = 130.0;
    double task_max_box_h_720 = 100.0;
    double task_side_dx_min_720 = 45.0;
    double task_side_dx_max_720 = 170.0;
    int seen_tile_min_hits = 2;
    double opposite_pair_tol_720 = 85.0;
    double behind_reveal_min_dy_720 = 85.0;
    double behind_reveal_max_dy_720 = 260.0;
    double behind_reveal_memory_guard_dy_720 = 85.0;
    double behind_reveal_line_margin_720 = 35.0;
    double behind_reveal_turn_margin_720 = 20.0;
    double behind_reveal_clear_margin_720 = 40.0;
    double behind_reveal_twin_row_tol_720 = 45.0;
    double behind_reveal_max_back_s = 1.50;
    double chop_memory_forget_ahead_dy_720 = -320.0;
    double chop_memory_forget_behind_dy_720 = 600.0;
    double chop_memory_match_px_720 = 55.0;
    double leg_near_px_720 = 100.0;
    int leg_min_inlier_rows = 14;
    double leg_inlier_px_720 = 7.0;

    double whole_min_fill = 0.30;
    double scan_win_radius_720 = 280.0;
    double track_match_tol_720 = 48.0;
    int track_max_misses = 3;
    double ready_along_tol_720 = 54.0;
};

// 林区选树巡收路线规划、视野检测与结算节拍热更新配置（对应 woodcutting.json:orchard）。
struct OrchardTuningProfile {
    double spacing_clamp_min = 24.0;
    double spacing_clamp_max = 80.0;
    double near_target_dist = 8.0;
    double correctable_dist = 32.0;
    double fast_lane_speed_px_per_s = 55.0;
    int fast_lane_min_ms = 180;
    int fast_lane_max_ms = 1100;
    double same_col_dx_max = 9.0;
    double same_col_dy_min = 24.0;
    double same_col_dy_max = 46.0;
    double across_dy_max = 13.0;
    double across_dx_min = 28.0;
    double across_dx_max = 50.0;
    double realign_dist = 14.0;
    double brake_dist = 5.0;
    double brake_scale = 0.65;
    double max_waypoint_px = 48.0;

    double visible_foliage_min_score = 0.02;
    double visible_hsv_hue_min = 30.0;
    double visible_hsv_hue_max = 155.0;
    double visible_hsv_sat_min = 0.20;
    double visible_hsv_val_min = 0.15;
    double orange_r_minus_b_min = 26.0;
    double orange_r_over_g_min = 1.24;
    common::Rect720 map_notice_roi_720{840, 108, 332, 172};
    int map_notice_min_area = 8000;
    int nameplate_tophat_min = 55;
    double scene_unchanged_mad = 1.5;
    double scene_restored_mad = 4.0;
    double chop_settle_max_s = 5.0;
};

// 伐木/果园全域热更新配置聚合（对应 data/task_profiles/woodcutting.json）。
struct WoodcuttingTuningProfile {
    int schema_version = 1;
    bool has_data = false;
    ChopTileTuningProfile chop_tile{};
    OrchardTuningProfile orchard{};

    [[nodiscard]] static WoodcuttingTuningProfile from_task_profile(const common::TaskProfile& profile);
};

// O(1) 指纹缓存加载器：按 TaskProfile::layer_fingerprint 自动感知 hotfix/ 与 overrides/ 热更变更。
[[nodiscard]] std::shared_ptr<const WoodcuttingTuningProfile> load_woodcutting_tuning_profile(
    const ResourceResolver* resolver);

// 线程局部作用域访问：供砍树点逻辑与果园纯函数在不破坏既有签名的前提下直接读取当前活动 POD 配置。
[[nodiscard]] bool has_active_woodcutting_profile() noexcept;
[[nodiscard]] const WoodcuttingTuningProfile& active_woodcutting_tuning_profile() noexcept;
[[nodiscard]] const ChopTileTuningProfile& active_chop_tile_profile() noexcept;
[[nodiscard]] const OrchardTuningProfile& active_orchard_profile() noexcept;

class ScopedWoodcuttingProfile {
public:
    explicit ScopedWoodcuttingProfile(const WoodcuttingTuningProfile* profile) noexcept;
    explicit ScopedWoodcuttingProfile(const ResourceResolver* resolver);
    ScopedWoodcuttingProfile(const ScopedWoodcuttingProfile&) = delete;
    ScopedWoodcuttingProfile& operator=(const ScopedWoodcuttingProfile&) = delete;
    ~ScopedWoodcuttingProfile() noexcept;

    // 仅当仍在创建线程且本作用域位于当前 TLS 栈顶（无内层嵌套遮蔽）时安全刷新快照与活动指针；
    // 若存在内层嵌套或跨线程调用则保留既有 owned_ 存活并返回 false，杜绝内层 prev_ 悬空 UAF。
    bool refresh(const ResourceResolver* resolver);

private:
    std::shared_ptr<const WoodcuttingTuningProfile> owned_;
    const WoodcuttingTuningProfile* prev_ = nullptr;
    const WoodcuttingTuningProfile* installed_ = nullptr;
    ScopedWoodcuttingProfile* prev_scope_ = nullptr;
    ScopedWoodcuttingProfile* child_scope_ = nullptr;
    std::thread::id owner_thread_{};
    bool active_ = false;
};

} // namespace petit
