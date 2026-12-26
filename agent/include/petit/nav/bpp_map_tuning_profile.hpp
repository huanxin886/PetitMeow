#pragma once

#include <memory>
#include <thread>

#include "petit/common/runtime/task_profile.hpp"

namespace petit::nav::bpp {

// M 大地图外海深水像素 HSV + BGR 差值判定阈值（对应 nav.json:bpp_map_rebuild.deep_ocean）。
struct BppDeepOceanProfile {
    int h_min = 95;
    int h_max = 134;
    int s_min = 45;
    int v_min = 22;
    int b_minus_g_min = -4;
    int b_minus_r_gt = 18;
};

// M 大地图浅水/赶海涉水区像素判定阈值（对应 nav.json:bpp_map_rebuild.shallow_water）。
struct BppShallowWaterProfile {
    int h_min = 72;
    int h_max = 97;
    int s_min = 45;
    int v_min = 22;
    int b_minus_r_min = 14;
};

// 越界边缘羽化采样海面中位色 HSV 过滤阈值（对应 nav.json:bpp_map_rebuild.edge_sea_sample）。
struct BppEdgeSeaSampleProfile {
    int h_min = 72;
    int h_max = 134;
    int s_min = 40;
};

// 自适应外围海面 Lab 采样失败/叠加时的 HSV 水体兜底阈值（对应 nav.json:bpp_map_rebuild.adaptive_sea_fallback）。
struct BppAdaptiveSeaFallbackProfile {
    int h_min = 74;
    int h_max = 136;
    int s_min_strict = 44;
    int s_min_relaxed = 40;
    int v_min = 22;
    int b_minus_r_min = 14;
};

// NVDB + BTID 逐格融合可行域与软代价参数（对应 nav.json:bpp_map_rebuild.fusion_costs）。
struct BppFusionCostsProfile {
    float bridge_cov_min = 0.15f;
    float walkable_cov_min = 0.19f;
    float walkable_hv_min = -2.0f;
    float cliff_cov_min = 0.45f;
    float cliff_soft_cost = 0.8f;
    float shallow_soft_cost = 0.25f;
    float low_cov_soft_cost = 0.40f;
    float low_cov_thr = 0.50f;
};

// 内陆碰撞孔洞与 2D 视觉伪建筑过滤阈值（对应 nav.json:bpp_map_rebuild.inland_hole_fill）。
struct BppInlandHoleFillProfile {
    float hole_cov_thr = 0.25f;
    int inland_cnt_min = 6;
    double inland_ratio_min = 0.40;
    double dry_ring_ratio_min = 0.25;
    int inland_holes_min = 5;
    double inland_hole_ratio_min = 0.26;
};

// 16x16 绿色区块晶格检测与双 IoU 联合打分权重（对应 nav.json:bpp_map_rebuild.chunk_lattice）。
struct BppChunkLatticeProfile {
    float peak_min_strength = 0.035f;
    float peak_rel_thr = 0.24f;
    double lattice_phase_tol_ratio = 0.12;
    double period_max = 750.0;
    float rim_q65_min = 0.18f;
    float sea_thr_min = 14.0f;
    float sea_thr_max = 30.0f;
    double dry_iou_weight = 0.88;
    double nondeep_iou_weight = 0.12;
};

// 赶海真浅滩涉水水深、外海单侧内缩、扫滩条带间距、沙滩车道偏置与草地/码头软代价（对应 nav.json:bpp_map_rebuild.coastal_shoal）。
struct BppCoastalShoalProfile {
    float shoal_nav_y_min = -0.58f;
    float shoal_deep_sea_inset_cells = 2.0f;
    float shoal_sweep_lane_spacing_cells = 8.0f;
    double beach_seaward_offset_px_720 = 68.0;
    double beach_inland_offset_px_720 = 140.0;
    double beach_non_preferred_half_penalty = 0.6;
    double grass_near_penalty_no_pickup = 2.2;
    double grass_deep_penalty_no_pickup = 4.0;
    double grass_near_penalty_with_pickup = 1.8;
    double grass_deep_penalty_with_pickup = 3.8;
    double dock_apron_penalty = 4.0;
};

// BPP 地图重建全域热更新纯 POD 配置（对应 data/task_profiles/nav.json:bpp_map_rebuild）。
// 仅在建图外层入口加载一次并绑定线程局部快照，热路径逐像素/逐格循环顶部按值拷贝后零开销读取。
struct BppMapTuningProfile {
    int schema_version = 1;
    bool has_data = false;
    BppDeepOceanProfile deep_ocean{};
    BppShallowWaterProfile shallow_water{};
    BppEdgeSeaSampleProfile edge_sea_sample{};
    BppAdaptiveSeaFallbackProfile adaptive_sea_fallback{};
    int black_bg_max_channel = 10;
    BppFusionCostsProfile fusion_costs{};
    BppInlandHoleFillProfile inland_hole_fill{};
    BppChunkLatticeProfile chunk_lattice{};
    BppCoastalShoalProfile coastal_shoal{};

    [[nodiscard]] static BppMapTuningProfile from_task_profile(const common::TaskProfile& profile);
};

// O(1) 指纹缓存加载器：按 TaskProfile::layer_fingerprint 自动感知 hotfix/ 与 overrides/ 热更变更。
[[nodiscard]] std::shared_ptr<const BppMapTuningProfile> load_bpp_map_tuning_profile(
    const ResourceResolver* resolver);

// 线程局部作用域访问：零修改 bpp_map_rebuild.hpp 公开函数签名即可将热更阈值注入建图与配准管线。
[[nodiscard]] bool has_active_bpp_map_tuning_profile() noexcept;
[[nodiscard]] const BppMapTuningProfile& active_bpp_map_tuning_profile() noexcept;

class ScopedBppMapTuningProfile {
public:
    explicit ScopedBppMapTuningProfile(const BppMapTuningProfile* profile) noexcept;
    explicit ScopedBppMapTuningProfile(const ResourceResolver* resolver);
    ScopedBppMapTuningProfile(const ScopedBppMapTuningProfile&) = delete;
    ScopedBppMapTuningProfile& operator=(const ScopedBppMapTuningProfile&) = delete;
    ~ScopedBppMapTuningProfile() noexcept;

    // 仅当仍在创建线程且本作用域位于当前 TLS 栈顶（无内层嵌套遮蔽）时安全刷新快照与活动指针；
    // 若存在内层嵌套或跨线程调用则保留既有 owned_ 存活并返回 false，杜绝内层 prev_ 悬空 UAF。
    bool refresh(const ResourceResolver* resolver);

private:
    std::shared_ptr<const BppMapTuningProfile> owned_;
    const BppMapTuningProfile* prev_ = nullptr;
    const BppMapTuningProfile* installed_ = nullptr;
    ScopedBppMapTuningProfile* prev_scope_ = nullptr;
    ScopedBppMapTuningProfile* child_scope_ = nullptr;
    std::thread::id owner_thread_{};
    bool active_ = false;
};

} // namespace petit::nav::bpp
