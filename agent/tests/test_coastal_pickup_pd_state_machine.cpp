#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <vector>

#include "petit/coastal/smooth_turn_servo.hpp"
#include "petit/explore/coastal_shoal_planner.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/terrain_zones.hpp"
#include "petit/tasks_v2.hpp"
#include "tasks/explore/coastal_pickup_pd_adapter.hpp"

namespace nav = petit::nav;
namespace ex = petit::explore;
namespace coastal = petit::coastal;

namespace {

struct SynthCoastMap {
    nav::WeightedTraversableGrid grid;
    nav::TerrainZonesData zones;
};

SynthCoastMap make_synth_coast_map() {
    constexpr int kW = 40;
    constexpr int kH = 30;
    nav::GridData base{};
    base.width = kW;
    base.height = kH;
    base.tile_size_px = 32.0;
    base.cells.assign(static_cast<std::size_t>(kW * kH),
                      static_cast<std::uint8_t>(nav::GridCellKind::Walkable));

    nav::TerrainZonesData zones{};
    zones.width = kW;
    zones.height = kH;
    zones.bits.assign(static_cast<std::size_t>(kW * kH), nav::TerrainZoneBits::None);
    zones.nav_y_mm.assign(static_cast<std::size_t>(kW * kH), 100);

    // y=0..6: 外海深海；y=7..12: 干沙滩；y=13..29: 内陆草地
    for (int r = 0; r < kH; ++r) {
        for (int c = 0; c < kW; ++c) {
            const std::size_t idx = zones.index(c, r);
            if (r <= 6) {
                base.set(c, r, nav::GridCellKind::WaterDeep);
                zones.bits[idx] = nav::TerrainZoneBits::DeepSeaExt;
                zones.nav_y_mm[idx] = nav::kNavYMissingMm;
            } else if (r <= 12) {
                zones.bits[idx] = nav::TerrainZoneBits::Beach | nav::TerrainZoneBits::NavWalkable;
            } else {
                zones.bits[idx] = nav::TerrainZoneBits::Grass | nav::TerrainZoneBits::NavWalkable;
            }
        }
    }
    SynthCoastMap out{};
    out.grid = ex::build_coastal_beach_weighted_grid(nav::WeightedTraversableGrid(base), zones, {});
    out.zones = std::move(zones);
    return out;
}

petit::Contour2DPlan make_straight_contour(petit::OceanSide side, double player_dist_px) {
    petit::Contour2DPlan plan{};
    plan.ocean_side = side;
    plan.bearing_deg = 0.0;
    plan.preview_bearing_deg = 0.0;
    plan.dist_to_lane_px = 0.0;
    plan.player_ocean_dist_px = player_dist_px;
    return plan;
}

} // namespace

// 1) 运行期单一事实源：纯 P/PD 强制禁用贝壳/珊瑚枝拾取，其余模式按 filter_mode != "none" 控制，但保留钳子与浅滩生物
PETIT_TEST(PurePdDisablesShellCoralPickupWhileOtherModesHonorFilterMode) {
    auto cfg_default = petit::CoastalPickupConfig::from_json("{}");
    EXPECT_EQ(cfg_default.nav_mode, std::string("hybrid_pd_map"));
    EXPECT_TRUE(cfg_default.auto_generate_hybrid_route);
    EXPECT_TRUE(petit::is_shell_coral_pickup_enabled(cfg_default));

    // 纯 P/PD 即使 JSON 传入 filter_mode="shell_coral" 也必须强制关闭贝壳与珊瑚枝拾取
    auto cfg_visual = petit::CoastalPickupConfig::from_json(
        R"({"nav_mode":"coastal_visual","filter_mode":"shell_coral","enable_tongs":true})");
    EXPECT_EQ(cfg_visual.nav_mode, std::string("coastal_visual"));
    EXPECT_FALSE(petit::is_shell_coral_pickup_enabled(cfg_visual));
    EXPECT_TRUE(cfg_visual.enable_tongs);

    // 混用/地图模式显式选 filter_mode="none" 时同样关闭贝壳与珊瑚枝拾取
    auto cfg_hybrid_none = petit::CoastalPickupConfig::from_json(
        R"({"nav_mode":"hybrid_pd_map","filter_mode":"none","auto_generate_hybrid_route":false})");
    EXPECT_FALSE(petit::is_shell_coral_pickup_enabled(cfg_hybrid_none));
    EXPECT_FALSE(cfg_hybrid_none.auto_generate_hybrid_route);

    auto cfg_map_on = petit::CoastalPickupConfig::from_json(
        R"({"nav_mode":"map_patrol","filter_mode":"shell_coral"})");
    EXPECT_TRUE(petit::is_shell_coral_pickup_enabled(cfg_map_on));
}

// 2) 禁/启贝壳时 P/PD 靠海 (50px) vs 靠沙滩内陆侧 (135px) 偏移切换 + 草地盲目甩开解禁（inland_grass_ratio=0）
PETIT_TEST(PdBeachOffsetSwitchesSeawardVsInlandAndUnlocksGrassBlindFling) {
    ex::CoastalPickupPdConfig cfg_no_pickup{};
    cfg_no_pickup.shell_coral_pickup_enabled = false;
    cfg_no_pickup.beach_seaward_offset_px_720 = 50.0;
    cfg_no_pickup.beach_inland_offset_px_720 = 135.0;

    ex::CoastalPickupPdConfig cfg_with_pickup = cfg_no_pickup;
    cfg_with_pickup.shell_coral_pickup_enabled = true;

    EXPECT_NEAR(ex::resolve_pickup_beach_offset_px_720(cfg_no_pickup), 50.0, 1e-6);
    EXPECT_NEAR(ex::resolve_pickup_beach_offset_px_720(cfg_with_pickup), 135.0, 1e-6);

    // 角色当前距水线 110px、海在左侧、前方无深海，视野含 15% 内陆草地：
    // - 禁捡贝壳（目标 50px）：角色偏内陆 60px -> P/PD 应向左（海侧，<0）温和回拉；
    // - 启捡贝壳（目标 135px）：角色仍在舒适带内且草地不触发盲目甩开 -> 保持舒适直行（0 滑屏）！
    ex::CoastalPickupPdAdapter pd_sea(cfg_no_pickup);
    ex::CoastalPickupPdAdapter pd_inland(cfg_with_pickup);

    ex::CoastalPickupTickInput in{};
    in.now_s = 1.0;
    in.dt_s = 0.20;
    in.ocean_side = petit::OceanSide::Left;
    in.raw_deep_ocean_ratio = 0.30;
    in.deep_ahead_water_ratio = 0.02;
    in.deep_feet_water_ratio = 0.0;
    in.inland_grass_ratio = 0.15; // 低于草地归岸阈值，不应触发草地盲甩
    in.beach_sand_ratio = 0.45;
    in.contour_plan = make_straight_contour(petit::OceanSide::Left, 110.0);

    const auto out_sea = pd_sea.step(in);
    const auto out_in = pd_inland.step(in);

    EXPECT_EQ(out_sea.state, ex::CoastalPickupState::CoastCruise);
    EXPECT_EQ(out_in.state, ex::CoastalPickupState::CoastCruise);
    EXPECT_NEAR(out_sea.target_beach_offset_px_720, 50.0, 1e-6);
    EXPECT_NEAR(out_in.target_beach_offset_px_720, 135.0, 1e-6);
    EXPECT_TRUE(out_sea.yaw_dx_px_720 < -5.0);
    EXPECT_NEAR(out_in.yaw_dx_px_720, 0.0, 1e-6);
}

// 3) 浅滩涉水放行 + 纯深海连续 2 帧硬拦截 + 目标趋近解除 60px 混水屏障
PETIT_TEST(ShallowWadeUnlockedWhilePureDeepSeaHardIntercepted) {
    ex::CoastalPickupPdConfig cfg{};
    cfg.deep_sea_hard_evade_ratio = 0.36;
    cfg.deep_sea_hard_evade_frames = 2;
    ex::CoastalPickupPdAdapter adapter(cfg);

    // 3a. 在真浅滩涉水中（on_tidal_flat=true, map_in_true_shoal=true, map_in_safe_wade=true, 纯深海前水=0.05）：放行不拦截！
    ex::CoastalPickupTickInput shallow_in{};
    shallow_in.now_s = 1.0;
    shallow_in.dt_s = 0.20;
    shallow_in.ocean_side = petit::OceanSide::Left;
    shallow_in.on_tidal_flat = true;
    shallow_in.tidal_ratio = 0.65;
    shallow_in.deep_ahead_water_ratio = 0.05;
    shallow_in.deep_feet_water_ratio = 0.02;
    shallow_in.raw_deep_ocean_ratio = 0.18;
    shallow_in.has_map_pose = true;
    shallow_in.map_in_true_shoal = true;
    shallow_in.map_in_safe_wade = true;
    shallow_in.shoal_sweep_requested = true;

    const auto out_wade = adapter.step(shallow_in);
    EXPECT_FALSE(out_wade.deep_sea_hard_intercept);
    EXPECT_TRUE(out_wade.shallow_wade_unlocked);
    EXPECT_EQ(out_wade.state, ex::CoastalPickupState::ShoalSweep);

    // 3b. 单帧纯深海尖峰（0.40）不误触发；连续第 2 帧（0.42）立即硬拦截进入 HazardRecover！
    shallow_in.now_s = 1.2;
    shallow_in.deep_ahead_water_ratio = 0.40;
    const auto out_deep1 = adapter.step(shallow_in);
    EXPECT_FALSE(out_deep1.deep_sea_hard_intercept);

    shallow_in.now_s = 1.4;
    shallow_in.deep_ahead_water_ratio = 0.42;
    const auto out_deep2 = adapter.step(shallow_in);
    EXPECT_TRUE(out_deep2.deep_sea_hard_intercept);
    EXPECT_EQ(out_deep2.state, ex::CoastalPickupState::HazardRecover);
    EXPECT_TRUE(out_deep2.should_invalidate_frame_caches);

    // 3c. 地图越过 S_safe 边界（map_in_safe_wade=false）立即硬拦截！
    ex::CoastalPickupPdAdapter adapter_map(cfg);
    ex::CoastalPickupTickInput unsafe_in = shallow_in;
    unsafe_in.deep_ahead_water_ratio = 0.05;
    unsafe_in.map_in_safe_wade = false;
    const auto out_unsafe = adapter_map.step(unsafe_in);
    EXPECT_TRUE(out_unsafe.deep_sea_hard_intercept);
    EXPECT_EQ(out_unsafe.state, ex::CoastalPickupState::HazardRecover);

    // 3d. 目标趋近安全门控：纯深海边缘在 x=300，浅滩目标在 x=330（距纯深海 30px < 旧 60px 屏障）放行；
    //     纯深海内目标在 x=250 严格拦截。
    petit::Image dummy_fv(1280, 720, 3);
    petit::CoastlineAnalysis deep_coast{};
    deep_coast.ahead_edge_x_720 = 300.0;
    double steer = 0.0;
    EXPECT_TRUE(ex::try_blend_pickup_target_steer(
        330.0, dummy_fv.view(), 1.0, deep_coast, petit::OceanSide::Left, /*in_shallow_wade=*/true, steer));
    EXPECT_FALSE(ex::try_blend_pickup_target_steer(
        250.0, dummy_fv.view(), 1.0, deep_coast, petit::OceanSide::Left, /*in_shallow_wade=*/true, steer));
}

// 4) 五态互斥与切态强制重置 PD + 草地进/出双阈值迟滞、2.5s 冷却与地图 Dijkstra 对准回岸
PETIT_TEST(FiveStateMutualExclusionResetAndGrassReturnHysteresisWithMap) {
    const auto m = make_synth_coast_map();
    ex::CoastalPickupPdConfig cfg{};
    cfg.grass_enter_confirm_frames = 2;
    cfg.grass_exit_confirm_frames = 2;
    cfg.grass_return_cooldown_s = 2.5;
    ex::CoastalPickupPdAdapter adapter(cfg);

    const int resets_init = adapter.pd_reset_count();
    ex::CoastalPickupTickInput in{};
    in.dt_s = 0.20;
    in.ocean_side = petit::OceanSide::Left;
    in.has_map_pose = true;
    in.map_pose_xy = nav::Vec2d{20.5, 20.5}; // 草地内部，距沙滩 y=12 达 8 格 > 1.5 格
    in.map_pose_yaw_deg = 90.0;              // 面朝正东，沙滩在正北 (0°) -> 需左转 (-90°)
    in.map_pose_yaw_known = true;
    in.map_in_safe_wade = true;
    in.coastal_grid = &m.grid;
    in.terrain_zones = &m.zones;

    // 帧 1：草地确认第 1 帧尚未切态
    in.now_s = 1.0;
    const auto r1 = adapter.step(in);
    EXPECT_EQ(r1.state, ex::CoastalPickupState::CoastCruise);

    // 帧 2：连续 2 帧确认进入 GrassReturn，强制重置 PD，且地图 Dijkstra 算出朝北 (0°) 回岸并左转 (yaw_dx < 0)
    in.now_s = 1.2;
    const auto r2 = adapter.step(in);
    EXPECT_EQ(r2.state, ex::CoastalPickupState::GrassReturn);
    EXPECT_TRUE(r2.state_changed);
    EXPECT_TRUE(r2.grass_return_used_map);
    EXPECT_TRUE(r2.grass_return_target_cell.has_value());
    EXPECT_TRUE(m.zones.is_beach(r2.grass_return_target_cell->x, r2.grass_return_target_cell->y));
    EXPECT_TRUE(r2.yaw_dx_px_720 < -30.0);
    EXPECT_TRUE(adapter.pd_reset_count() > resets_init);

    // 回到沙滩第 1 帧：迟滞窗保持 GrassReturn
    in.now_s = 2.0;
    in.map_pose_xy = nav::Vec2d{20.5, 11.5}; // 已落入 Beach
    const auto r3 = adapter.step(in);
    EXPECT_EQ(r3.state, ex::CoastalPickupState::GrassReturn);

    // 回到沙滩第 2 帧：连续 2 帧确认退出 GrassReturn 回 CoastCruise，启动 2.5s 冷却
    const int resets_before_exit = adapter.pd_reset_count();
    in.now_s = 2.2;
    const auto r4 = adapter.step(in);
    EXPECT_EQ(r4.state, ex::CoastalPickupState::CoastCruise);
    EXPECT_TRUE(r4.state_changed);
    EXPECT_TRUE(adapter.pd_reset_count() > resets_before_exit);
    EXPECT_NEAR(adapter.grass_return_cooldown_until_s(), 4.7, 1e-6);

    // 冷却期（now=3.0 < 4.7）即使瞬时站回草地也不立刻重入（防岸边震荡）
    in.map_pose_xy = nav::Vec2d{20.5, 20.5};
    in.now_s = 3.0;
    EXPECT_EQ(adapter.step(in).state, ex::CoastalPickupState::CoastCruise);
    in.now_s = 3.2;
    EXPECT_EQ(adapter.step(in).state, ex::CoastalPickupState::CoastCruise);

    // 互斥交互态优先级：CaptureInteract 立即切态并重置 PD
    const int resets_before_cap = adapter.pd_reset_count();
    in.now_s = 3.4;
    in.capture_or_interact_active = true;
    const auto r_cap = adapter.step(in);
    EXPECT_EQ(r_cap.state, ex::CoastalPickupState::CaptureInteract);
    EXPECT_TRUE(r_cap.state_changed);
    EXPECT_FALSE(r_cap.walk_forward);
    EXPECT_TRUE(adapter.pd_reset_count() > resets_before_cap);
}

// 5) 零副作用回归：海钓默认 PureYawEdgePDController 黄金配置与输出严格保持不变
PETIT_TEST(FishingDefaultPureYawEdgePdGoldenOutputUnchanged) {
    coastal::PureYawEdgePDConfig def_cfg{};
    EXPECT_NEAR(def_cfg.target_dist_px, 36.0, 1e-9);
    EXPECT_NEAR(def_cfg.lane_comfort_hi_px, 85.0, 1e-9);
    EXPECT_NEAR(def_cfg.aw_safe, 0.18, 1e-9);

    coastal::PureYawEdgePDController ctrl(def_cfg);
    coastal::PureYawEdgePDInput in{};
    in.ocean_side = petit::OceanSide::Left;
    in.contour_bearing_deg = 18.0;
    in.preview_bearing_deg = 12.0;
    in.dist_to_lane_px = 20.0;
    in.raw_deep_ocean_ratio = 0.32;
    in.raw_ahead_water_ratio = 0.05;
    in.ctrl_ocean_dist_px = 42.0;
    in.inland_grass_ratio = 0.0;
    in.dt_s = 0.10;

    const auto out = ctrl.step(in);
    // 单拍确定性黄金验证：18° 右偏在纯航向区，soft_prop = 18.0 -> u = 0.62 * 18.0 = 11.16 -> alpha=0.62 -> cmd = 6.9192
    EXPECT_NEAR(out.yaw_dx_px, 0.62 * (0.62 * 18.0), 1e-3);
    EXPECT_FALSE(out.need_pivot);
}

// 6) 赶海自动疾跑配置解析与安全门控回归（直行放行，转弯/深海/栈桥/礁石/警戒/单指/冷却全拦截）
PETIT_TEST(AutoSprintConfigAndSafetyGateGuardsTurnsHazardsAndCaptures) {
    const auto cfg_def = petit::CoastalPickupConfig::from_json("{}");
    EXPECT_TRUE(cfg_def.auto_sprint);

    const auto cfg_off = petit::CoastalPickupConfig::from_json(R"({"auto_sprint":false})");
    EXPECT_FALSE(cfg_off.auto_sprint);

    const auto cfg_alias = petit::CoastalPickupConfig::from_json(R"({"enable_sprint":false})");
    EXPECT_FALSE(cfg_alias.auto_sprint);

    ex::CoastalPickupSprintGateInput base{};
    base.auto_sprint_enabled = true;
    base.multitouch_available = true;
    base.commanded_walk = true;
    base.walk_mag = 1.0;
    base.state = ex::CoastalPickupState::CoastCruise;
    base.now_s = 10.0;
    base.suppress_until_s = 5.0;

    // 正常直线巡航与浅滩直线扫滩放行
    EXPECT_TRUE(ex::should_engage_coastal_pickup_sprint(base));
    {
        auto in = base;
        in.state = ex::CoastalPickupState::ShoalSweep;
        EXPECT_TRUE(ex::should_engage_coastal_pickup_sprint(in));
    }

    // 开关关闭 / 无障碍单指 / 非满推 -> 拦截
    {
        auto in = base; in.auto_sprint_enabled = false;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.multitouch_available = false;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.walk_mag = 0.6;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }

    // 捕获交互态 / 草地回岸 / 危险恢复 / 冷却期内 -> 拦截
    {
        auto in = base; in.state = ex::CoastalPickupState::CaptureInteract;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.state = ex::CoastalPickupState::GrassReturn;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.suppress_until_s = 10.5;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }

    // 大转弯 / 礁石避让 / 龙虾警戒 / 深海 / 木栈桥 / 卡滞丢海 -> 全拦截
    {
        auto in = base; in.abs_yaw_dx_720 = 55.0;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.reef_avoid_blocked = true;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.lobster_warning_active = true;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.deep_ahead_water_ratio = 0.25;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.pier_ahead_ratio = 0.12;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.stall_ticks = 1;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    // 失海（无海岸/浅滩视觉与地图证据）或踏入内陆草地/雪地 (>=22%) -> 立即拦截疾跑，严防内陆雪林狂奔
    {
        auto in = base; in.has_coastal_evidence = false;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.inland_snow_ratio = 0.24;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
    {
        auto in = base; in.inland_grass_ratio = 0.12; in.inland_snow_ratio = 0.11;
        EXPECT_FALSE(ex::should_engage_coastal_pickup_sprint(in));
    }
}

PETIT_TEST(ReturnShoreGoalLockPreventsMidlineOscillationAndEscapesStall) {
    ex::ReturnShoreGoalLockState st{};
    // 1. 首次锁存西南岸 (74, 162)
    const auto d1 = ex::update_locked_return_shore_goal(
        st, 10.0, petit::nav::Vec2d{94.0, 147.0}, /*on_coast_cell=*/false, petit::Point{74, 162});
    EXPECT_TRUE(d1.active_goal.has_value());
    EXPECT_EQ(d1.active_goal->x, 74);
    EXPECT_EQ(d1.active_goal->y, 162);
    EXPECT_TRUE(d1.switched);

    // 2. 往西南绕障走 4 格后出现反方向东南候选 (105, 161)（距离差距极小）-> 严禁切标折返！
    const auto d2 = ex::update_locked_return_shore_goal(
        st, 12.0, petit::nav::Vec2d{90.0, 148.0}, /*on_coast_cell=*/false, petit::Point{105, 161});
    EXPECT_TRUE(d2.active_goal.has_value());
    EXPECT_EQ(d2.active_goal->x, 74);
    EXPECT_EQ(d2.active_goal->y, 162);
    EXPECT_FALSE(d2.switched);

    // 3. 原地卡阻 >= 8s 无进展 -> 触发死胡同拉黑并释放旧目标，下拍平滑切往新候选 (105, 161)
    const auto d3 = ex::update_locked_return_shore_goal(
        st, 21.0, petit::nav::Vec2d{90.0, 148.0}, /*on_coast_cell=*/false, petit::Point{105, 161});
    EXPECT_TRUE(d3.stalled_blocked);
    EXPECT_TRUE(d3.active_goal.has_value());
    EXPECT_EQ(d3.active_goal->x, 105);
    EXPECT_EQ(d3.active_goal->y, 161);

    // 4. 抵达海滩且进入 3 格内 -> 自动释放回岸锁
    const auto d4 = ex::update_locked_return_shore_goal(
        st, 26.0, petit::nav::Vec2d{104.5, 160.0}, /*on_coast_cell=*/true, std::nullopt);
    EXPECT_FALSE(d4.active_goal.has_value());
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
